// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_panel_registry.h"
#include "bounded_json.h"
#include "r4_x870e_a.h"
#include "r8_amd_gaps.h"
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace octool::core;

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        if (cancelAfterDelays >= 0 && static_cast<int>(delayCount) >= cancelAfterDelays) return -ECANCELED;
        now_ += us;
        ++delayCount;
        return 0;
    }
    std::uint64_t now_ = 0;
    unsigned delayCount = 0;
    int cancelAfterDelays = -1;
};

struct IoEvent {
    bool write;
    std::uint16_t port;
    std::uint32_t value;
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    MockClock clk;
    std::vector<IoEvent> ioLog;
    std::deque<std::uint32_t> port66Queue;
    std::deque<std::uint32_t> port62Queue;
    std::uint32_t defaultPort66 = 0x01u; // IBF=0, OBF=1
    std::uint32_t defaultPort62 = 0x5au;
    int ioFailCode = 0;

    std::map<std::uint64_t, std::uint64_t> mem;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> memWrites;
    int memFailCode = 0;

    std::map<std::uint32_t, std::uint32_t> smn;
    std::uint32_t lastSmnIndex = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> smnWrites;
    int pciFailCode = 0;
    CpuIdReply cpuidLeaf0;
    unsigned memReadOps = 0;
    unsigned pciReadOps = 0;

    int checkpoint() const override { return 0; }

    int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
        out = 0;
        if (ioFailCode != 0) return ioFailCode;
        if (port == 0x66u) {
            if (!port66Queue.empty()) {
                out = port66Queue.front();
                port66Queue.pop_front();
            } else {
                out = defaultPort66;
            }
        } else if (port == 0x62u) {
            if (!port62Queue.empty()) {
                out = port62Queue.front();
                port62Queue.pop_front();
            } else {
                out = defaultPort62;
            }
        }
        ioLog.push_back({false, port, out});
        return 0;
    }

    int ioWrite(std::uint16_t port, int, std::uint32_t value) override {
        if (ioFailCode != 0) return ioFailCode;
        ioLog.push_back({true, port, value});
        return 0;
    }

    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }

    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        ++memReadOps;
        out = 0;
        if (memFailCode != 0) return memFailCode;
        const std::map<std::uint64_t, std::uint64_t>::const_iterator it = mem.find(phys);
        if (it != mem.end()) out = it->second;
        return 0;
    }

    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        if (memFailCode != 0) return memFailCode;
        mem[phys] = value;
        memWrites.push_back(std::make_pair(phys, value));
        return 0;
    }

    int pciRead(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, int, std::uint32_t &out) override {
        ++pciReadOps;
        out = 0;
        if (pciFailCode != 0) return pciFailCode;
        if (bus == 0u && dev == 0u && fn == 0u && off == 0xfcu) {
            const std::map<std::uint32_t, std::uint32_t>::const_iterator it = smn.find(lastSmnIndex);
            if (it != smn.end()) out = it->second;
        }
        return 0;
    }

    int pciWrite(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, int, std::uint32_t value) override {
        if (pciFailCode != 0) return pciFailCode;
        if (bus == 0u && dev == 0u && fn == 0u) {
            if (off == 0xf8u) lastSmnIndex = value;
            else if (off == 0xfcu) {
                smn[lastSmnIndex] = value;
                smnWrites.push_back(std::make_pair(lastSmnIndex, value));
            }
        }
        return 0;
    }

    int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { out = 0; return 0; }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return 0; }
    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        return (leaf == 0x00000000u) ? cpuidLeaf0 : CpuIdReply();
    }
    R8Clock &clock() override { return clk; }
};

struct EcOp {
    bool write;
    std::uint8_t bank;
    std::uint8_t offset;
    std::uint8_t value;
};

class MockEcTransport final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    std::deque<std::uint8_t> status01Queue;
    std::vector<EcOp> ops;
    unsigned stopCount = 0;
    unsigned startCount = 0;
    bool stopped = false;
    int writeFailCode = 0;
    int readFailCode = 0;
    int failOnWriteIndex = -1;
    int startEcFailCode = 0;
    int stopEcFailCode = 0;
    unsigned writeCounter = 0;

    void seed(std::uint8_t bank, std::uint8_t off, std::uint8_t val) {
        ram[static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8) | off)] = val;
    }

    std::uint8_t peek(std::uint8_t bank, std::uint8_t off) const {
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8) | off);
        const std::map<std::uint16_t, std::uint8_t>::const_iterator it = ram.find(key);
        return (it != ram.end()) ? it->second : 0u;
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        out = 0;
        if (readFailCode != 0) return readFailCode;
        if (bank == 0u && offset == 0x01u) {
            if (!status01Queue.empty()) {
                out = status01Queue.front();
                status01Queue.pop_front();
            } else {
                out = 0x80u;
            }
        } else {
            out = peek(bank, offset);
        }
        ops.push_back({false, bank, offset, out});
        return 0;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        if (writeFailCode != 0) return writeFailCode;
        if (failOnWriteIndex >= 0 && static_cast<int>(writeCounter) == failOnWriteIndex) return -ETIMEDOUT;
        ++writeCounter;
        ram[static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8) | offset)] = value;
        ops.push_back({true, bank, offset, value});
        return 0;
    }

    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        out = 0;
        std::uint8_t lo = 0, hi = 0;
        int rc = readEcRamByte(bank, offset, lo);
        if (rc != 0) return rc;
        rc = readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        if (rc != 0) return rc;
        out = static_cast<std::uint16_t>(lo | (static_cast<unsigned>(hi) << 8));
        return 0;
    }

    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        int rc = writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xffu));
        if (rc != 0) return rc;
        return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                              static_cast<std::uint8_t>((value >> 8) & 0xffu));
    }

    int stopEc() override {
        if (stopEcFailCode != 0) return stopEcFailCode;
        ++stopCount;
        stopped = true;
        return writeEcRamByte(4, 0x00, 0x00);
    }

    int startEc() override {
        if (startEcFailCode != 0) return startEcFailCode;
        ++startCount;
        stopped = false;
        return writeEcRamByte(4, 0x00, 0x02);
    }

    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *buf, std::size_t len) override {
        if (!buf || len == 0 || len > 32) return -EINVAL;
        std::memset(buf, 0, len);
        return 0;
    }

    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *buf, std::size_t len) override {
        if (!buf || len == 0 || len > 32) return -EINVAL;
        return 0;
    }
};

struct SmbWriteOp {
    bool isWord;
    std::uint8_t addr;
    std::uint8_t cmd;
    std::uint16_t value;
};

class MockFchSmbus final : public R8SmbusI2cTransport {
public:
    std::vector<SmbWriteOp> writes;
    int failCode = 0;

    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *diag) override {
        if (diag) { diag->error = failCode; diag->polls = 1; diag->rawStatus = 0; }
        return failCode == 0 ? R8BusProbeStatus::Hit : R8BusProbeStatus::BusError;
    }
    int readByte(std::uint8_t, std::uint8_t, std::uint8_t &out, R8BusStatus *) override { out = 0; return failCode; }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *) override {
        if (failCode != 0) return failCode;
        writes.push_back({false, addr, cmd, val});
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override { out = 0; return failCode; }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val, R8BusStatus *) override {
        if (failCode != 0) return failCode;
        writes.push_back({true, addr, cmd, val});
        return 0;
    }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int resetController() override { return 0; }
};

void writeLe32(std::vector<std::uint8_t> &buf, std::size_t byteOffset, std::uint32_t word) {
    buf[byteOffset]     = static_cast<std::uint8_t>(word & 0xffu);
    buf[byteOffset + 1] = static_cast<std::uint8_t>((word >> 8) & 0xffu);
    buf[byteOffset + 2] = static_cast<std::uint8_t>((word >> 16) & 0xffu);
    buf[byteOffset + 3] = static_cast<std::uint8_t>((word >> 24) & 0xffu);
}

std::uint32_t floatBits(float v) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

std::string toHexBytes(const std::vector<std::uint8_t> &bytes) {
    static const char d[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2u);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        out += d[bytes[i] >> 4];
        out += d[bytes[i] & 0xfu];
    }
    return out;
}

// ---------------------------------------------------------------------------
// Group 1: Direct-Port EC (0x66/0x62 + wait_free + wait_obf) & EC-SMBus Polls
// ---------------------------------------------------------------------------
void testDirectPortEcAndSmbus() {
    // 1a. Exact 6-write port 0x66/0x62 sequence for EC::Wr_ECRAM
    {
        MockLowLevelBus bus;
        bus.defaultPort66 = 0x00u; // IBF=0
        R8AmdEcPortConfig cfg;
        cfg.limits.maxStatusPolls = 8;
        R8AmdEcPortClient ec(bus, cfg);
        assert(ec.writeEcRamByte(0x03, 0x6e, 0xab) == 0);
        std::vector<IoEvent> writes;
        for (std::size_t i = 0; i < bus.ioLog.size(); ++i) {
            if (bus.ioLog[i].write) writes.push_back(bus.ioLog[i]);
        }
        assert(writes.size() == 6u);
        assert(writes[0].port == 0x66u && writes[0].value == 0x81u);
        assert(writes[1].port == 0x62u && writes[1].value == 0xffu);
        assert(writes[2].port == 0x62u && writes[2].value == 0x03u);
        assert(writes[3].port == 0x66u && writes[3].value == 0x81u);
        assert(writes[4].port == 0x62u && writes[4].value == 0x6eu);
        assert(writes[5].port == 0x62u && writes[5].value == 0xabu);
    }

    // 1b. Bounded wait_free timeout when IBF bit 1 stays stuck high (never hangs!)
    {
        MockLowLevelBus bus;
        bus.defaultPort66 = 0x02u; // IBF=1 forever
        R8AmdEcPortConfig cfg;
        cfg.limits.maxStatusPolls = 5;
        cfg.limits.pollDelayUs = 10;
        R8AmdEcPortClient ec(bus, cfg);
        assert(ec.writeEcRamByte(0x03, 0x6e, 0x01) == -ETIMEDOUT);
        assert(ec.stats().waitFreePolls == 5u);
        assert(bus.clk.nowUs() == 40u);
        // Verify ZERO port writes were issued.
        for (std::size_t i = 0; i < bus.ioLog.size(); ++i) assert(!bus.ioLog[i].write);
    }

    // 1c. Bounded EC::Rd_ECRAM + wait_obf retry timeout (ELF 0x4c2ae8 was infinite!)
    {
        MockLowLevelBus bus;
        bus.defaultPort66 = 0x00u; // IBF=0, OBF=0 forever
        R8AmdEcPortConfig cfg;
        cfg.limits.maxStatusPolls = 4;
        cfg.limits.maxObfRetries = 4;
        cfg.maxReadAttempts = 3;
        cfg.mode = R8AmdExecMode::FaithfulElfReplay;
        cfg.obfDelayUs = 30;
        R8AmdEcPortClient ec(bus, cfg);
        std::uint8_t val = 0xee;
        assert(ec.readEcRamByte(0x02, 0x5d, val) == -ETIMEDOUT);
        assert(val == 0u); // Output cleared on error
        assert(ec.stats().readRetries == 2u);
        assert(ec.stats().waitObfPolls == 15u); // 3 attempts * (1 + 4 retries)
        assert(bus.clk.nowUs() == 3u * 4u * 30u); // 120 us per attempt
    }

    // 1d. EC::Rd_ECRAM succeeds on retry #2 when OBF asserts
    {
        MockLowLevelBus bus;
        // 4 wait_free for bank select + 2 wait_free for attempt 1 -> 6 IBF=0 reads
        for (int i = 0; i < 6; ++i) bus.port66Queue.push_back(0x00u);
        // Attempt 1 wait_obf: 5 polls with OBF=0
        for (int i = 0; i < 5; ++i) bus.port66Queue.push_back(0x00u);
        // Attempt 2 in SafeHardwareWrite: 3 wait_free (before 0x80, after 0x80, after offset) + OBF=1 on 2nd poll
        bus.port66Queue.push_back(0x00u);
        bus.port66Queue.push_back(0x00u);
        bus.port66Queue.push_back(0x00u);
        bus.port66Queue.push_back(0x00u); // wait_obf poll 0 miss
        bus.port66Queue.push_back(0x01u); // wait_obf poll 1 hit!
        bus.port62Queue.push_back(0xc7u);
        R8AmdEcPortConfig cfg;
        cfg.limits.maxObfRetries = 4;
        cfg.maxReadAttempts = 3;
        R8AmdEcPortClient ec(bus, cfg);
        std::uint8_t val = 0;
        assert(ec.readEcRamByte(0x04, 0x07, val) == 0);
        assert(val == 0xc7u);
        assert(ec.stats().readRetries == 1u);
    }

    // 1d2. Regression: SafeHardwareWrite calls waitFree() before retrying 0x80 on attempt > 0
    //      (IBF=1 on retry aborts with -ETIMEDOUT without issuing 2nd outb(0x66, 0x80))
    {
        MockLowLevelBus bus;
        // 4 wait_free for bank select + 2 wait_free for attempt 0 + 2 wait_obf misses (maxObfRetries=1)
        for (int i = 0; i < 8; ++i) bus.port66Queue.push_back(0x00u);
        // Attempt 1 pre-0x80 waitFree: IBF=1 forever!
        bus.defaultPort66 = 0x02u;
        R8AmdEcPortConfig cfg;
        cfg.limits.maxStatusPolls = 3;
        cfg.limits.maxObfRetries = 1;
        cfg.maxReadAttempts = 2;
        cfg.mode = R8AmdExecMode::SafeHardwareWrite;
        R8AmdEcPortClient ec(bus, cfg);
        std::uint8_t val = 0xaa;
        assert(ec.readEcRamByte(0x04, 0x07, val) == -ETIMEDOUT);
        assert(val == 0u);
        unsigned cmd80Writes = 0;
        for (std::size_t i = 0; i < bus.ioLog.size(); ++i) {
            if (bus.ioLog[i].write && bus.ioLog[i].port == 0x66u && bus.ioLog[i].value == 0x80u) {
                ++cmd80Writes;
            }
        }
        assert(cmd80Writes == 1u); // 2nd 0x80 was NEVER issued while IBF=1!
    }

    // 1e. EC-SMBus poll-50 restart quirk: FaithfulElfReplay restarts vs SafeHardwareWrite completes cleanly
    {
        MockEcTransport ec;
        MockClock clk;
        for (int i = 0; i < 50; ++i) ec.status01Queue.push_back(0x00u); // polls 0..49 busy
        ec.status01Queue.push_back(0x80u); // poll 50 ready -> triggers legacy restart!
        ec.status01Queue.push_back(0x80u); // 2nd submission poll 0 ready
        R8AmdEcSmbusClient smbReplay(ec, clk, R8AmdExecMode::FaithfulElfReplay, 52, 100, 2);
        assert(smbReplay.writeByte(0x22, 0x01, 0x0a) == 0);
        assert(smbReplay.stats().legacyPoll50Restarts == 1u);

        MockEcTransport ecSafe;
        MockClock clkSafe;
        for (int i = 0; i < 50; ++i) ecSafe.status01Queue.push_back(0x00u);
        ecSafe.status01Queue.push_back(0x80u); // poll 50 ready -> Safe mode finishes immediately!
        R8AmdEcSmbusClient smbSafe(ecSafe, clkSafe, R8AmdExecMode::SafeHardwareWrite, 52, 100, 2);
        assert(smbSafe.writeByte(0x22, 0x01, 0x0a) == 0);
        assert(smbSafe.stats().legacyPoll50Restarts == 0u);
        assert(smbSafe.stats().totalPolls == 51u);
    }

    // 1f. EC-SMBus timeout and bus error handling
    {
        MockEcTransport ec;
        MockClock clk;
        for (int i = 0; i < 60; ++i) ec.status01Queue.push_back(0x00u); // never sets bit 7
        R8AmdEcSmbusClient smbSafe(ec, clk, R8AmdExecMode::SafeHardwareWrite, 52, 100, 2);
        assert(smbSafe.writeWord(0x88, 0x28, 0xc8c3u) == -ETIMEDOUT);
        assert(smbSafe.stats().timeoutCount == 1u);

        MockEcTransport ecErr;
        MockClock clkErr;
        ecErr.status01Queue.push_back(0x85u); // bit 7 done, error bits 0x05 set
        R8AmdEcSmbusClient smbErr(ecErr, clkErr, R8AmdExecMode::SafeHardwareWrite, 52, 100, 2);
        assert(smbErr.writeByte(0x22, 0x02, 0x01) == -EIO);

        // probeDevice returns clean Miss (rc==0, present==false) on completed NACK
        ecErr.status01Queue.push_back(0x84u);
        bool present = true;
        std::uint8_t rawSt = 0;
        assert(smbErr.probeDevice(0x6c, present, rawSt) == 0);
        assert(!present);
        assert(rawSt == 0x84u);

        // probeDevice in FaithfulElfReplay reads status immediately without waiting for bit 7
        MockEcTransport ecRepProbe;
        MockClock clkRepProbe;
        ecRepProbe.status01Queue.push_back(0x00u); // bit 7 == 0, low 5 bits == 0 -> Replay accepts!
        R8AmdEcSmbusClient smbRepProbe(ecRepProbe, clkRepProbe, R8AmdExecMode::FaithfulElfReplay, 52, 100, 2);
        bool repPresent = false;
        std::uint8_t repRaw = 0xffu;
        assert(smbRepProbe.probeDevice(0xd2, repPresent, repRaw) == 0);
        assert(repPresent && repRaw == 0x00u);
    }

    // 1g. R8AmdEcPortClient word helpers, stopEc/startEc, I2C 0x30/0x31, and cancellation
    {
        MockLowLevelBus bus;
        bus.defaultPort66 = 0x01u; // IBF=0, OBF=1
        bus.defaultPort62 = 0x80u; // EC bank 0 status bit 7 ready
        R8AmdEcPortConfig cfg;
        R8AmdEcPortClient ec(bus, cfg);
        assert(ec.stopEc() == 0);
        assert(ec.startEc() == 0);
        assert(ec.writeEcRamWord(0x03, 0xfe, 0x1234u) == 0);
        assert(ec.writeEcRamWord(0x03, 0xff, 0x1234u) == -EINVAL);
        std::uint16_t w = 0;
        assert(ec.readEcRamWord(0x03, 0xff, w) == -EINVAL);
        assert(ec.readEcRamWord(0x03, 0x10, w) == 0);
        assert(w == 0x8080u);

        std::uint8_t tx[8] = {0x64, 0, 0, 0, 1, 2, 3, 4};
        std::uint8_t rx[4] = {0, 0, 0, 0};
        assert(ec.writeEcI2c(0xd2, 0xf0, tx, 0u) == -EINVAL);
        assert(ec.writeEcI2c(0xd2, 0xf0, tx, 33u) == -EINVAL);
        assert(ec.writeEcI2c(0xd2, 0xf0, tx, 8u) == 0);
        assert(ec.readEcI2c(0xd2, 0xf0, rx, 0u) == -EINVAL);
        assert(ec.readEcI2c(0xd2, 0xf0, rx, 4u) == 0);

        // Clock cancellation stops waitFree immediately with -ECANCELED
        MockLowLevelBus busCancel;
        busCancel.defaultPort66 = 0x02u; // IBF=1
        busCancel.clk.cancelAfterDelays = 1;
        R8AmdEcPortClient ecCancel(busCancel, cfg);
        assert(ecCancel.writeEcRamByte(0, 0, 0) == -ECANCELED);
    }
}

// ---------------------------------------------------------------------------
// Group 2: WRX90E / TRX50 Named Panel (tr5_mb2) pushButton & pushButton_2
// ---------------------------------------------------------------------------
void testTr5Mb2Buttons() {
    // 2a. Exact 12-field write order, formulas, Enable checked=true, Safe vs Replay VSOC blocker
    {
        MockEcTransport ec;
        MockClock clk;
        ec.seed(2, 0x5c, 0xffu);
        ec.seed(2, 0x5d, 0x00u);

        R8Tr5Mb2FirstRequest req;
        req.enableChecked = true;
        req.edits["lineEdit"]    = "1200"; // (1200-245)/5 = 191 (0x00bf)
        req.edits["lineEdit_2"]  = "1100"; // (1100-245)/5 = 171 (0x00ab)
        req.edits["lineEdit_3"]  = "";     // empty so Safe allows lineEdit_22!
        req.edits["lineEdit_5"]  = "";     // empty so Safe allows lineEdit_23!
        req.edits["lineEdit_7"]  = "1250"; // 1250 / 3.90625 = 320 (0x0140)
        req.edits["lineEdit_4"]  = "1750"; // <1800 -> ((1800-1750)/10)|0x80 = 0x85
        req.edits["lineEdit_12"] = "1050"; // >=1000 -> (1050-1000)/5 = 10 (0x0a)
        req.edits["lineEdit_17"] = "2400"; // 2400 / 6.25 = 384 (0x0180)
        req.edits["lineEdit_20"] = "-25";  // blocked by lineEdit
        req.edits["lineEdit_21"] = "15";   // blocked by lineEdit_2
        req.edits["lineEdit_22"] = "-10";  // Safe: allowed (lineEdit_3 empty)! Replay: blocked by lineEdit_2!
        req.edits["lineEdit_23"] = "20";   // Safe: allowed (lineEdit_5 empty)! Replay: blocked by lineEdit_2!

        R8Tr5Mb2Controller ctrlSafe(ec, clk, false, R8AmdExecMode::SafeHardwareWrite);
        const R8Tr5Mb2FirstResult rSafe = ctrlSafe.applyFirst(req);
        assert(rSafe.error == 0);
        assert(rSafe.appliedModalShown && rSafe.refreshCalled);
        assert(!rSafe.pushButton7BoundOnLinuxR8);
        assert(rSafe.fieldEvents.size() == 10u);
        assert(rSafe.fieldEvents[0].control == "lineEdit" && rSafe.fieldEvents[0].encodedValue == 191u);
        assert(rSafe.fieldEvents[1].control == "lineEdit_2" && rSafe.fieldEvents[1].encodedValue == 171u);
        assert(rSafe.fieldEvents[2].control == "lineEdit_7" && rSafe.fieldEvents[2].encodedValue == 320u);
        assert(rSafe.fieldEvents[3].control == "lineEdit_4" && rSafe.fieldEvents[3].encodedValue == 0x85u);
        assert(rSafe.fieldEvents[4].control == "lineEdit_12" && rSafe.fieldEvents[4].encodedValue == 0x0au);
        assert(rSafe.fieldEvents[5].control == "lineEdit_17" && rSafe.fieldEvents[5].encodedValue == 0x0180u);
        assert(rSafe.fieldEvents[6].control == "lineEdit_20" && rSafe.fieldEvents[6].blocked);
        assert(rSafe.fieldEvents[7].control == "lineEdit_21" && rSafe.fieldEvents[7].blocked);
        assert(rSafe.fieldEvents[8].control == "lineEdit_22" && !rSafe.fieldEvents[8].blocked);
        assert(rSafe.fieldEvents[8].encodedValue == static_cast<std::uint16_t>(-2));
        assert(rSafe.fieldEvents[9].control == "lineEdit_23" && !rSafe.fieldEvents[9].blocked);
        assert(rSafe.fieldEvents[9].encodedValue == 4u);
        assert(ec.peek(3, 0x6e) == 0x01u && ec.peek(3, 0x6f) == 0x80u);
        assert(rSafe.enable5cAfter == 0xfdu);
        assert(rSafe.enable5dAfter == 0x08u);

        // Replay parity check: lineEdit_22 and lineEdit_23 BOTH blocked by lineEdit_2!
        MockEcTransport ecRep;
        MockClock clkRep;
        ecRep.seed(2, 0x5c, 0xffu);
        ecRep.seed(2, 0x5d, 0x08u);
        req.enableChecked = false;
        R8Tr5Mb2Controller ctrlRep(ecRep, clkRep, false, R8AmdExecMode::FaithfulElfReplay);
        const R8Tr5Mb2FirstResult rRep = ctrlRep.applyFirst(req);
        assert(rRep.error == 0);
        assert(rRep.fieldEvents[8].control == "lineEdit_22" && rRep.fieldEvents[8].blocked &&
               rRep.fieldEvents[8].blocker == "lineEdit_2");
        assert(rRep.fieldEvents[9].control == "lineEdit_23" && rRep.fieldEvents[9].blocked &&
               rRep.fieldEvents[9].blocker == "lineEdit_2");
        assert(rRep.enable5dAfter == 0x00u); // Unchecked cleared bit 3
    }

    // 2b. SafeHardwareWrite rejects invalid inputs with -EINVAL and ZERO bus writes,
    //     and blocks lineEdit_22/23 on VDDIO (lineEdit_3) / Vcore1 (lineEdit_5) while propagating EC timeouts
    {
        MockEcTransport ec;
        MockClock clk;
        R8Tr5Mb2FirstRequest badReq;
        badReq.edits["lineEdit"] = "200"; // < 245 mV underflow hazard
        R8Tr5Mb2Controller ctrl(ec, clk, false, R8AmdExecMode::SafeHardwareWrite);
        const R8Tr5Mb2FirstResult r = ctrl.applyFirst(badReq);
        assert(r.error == -EINVAL);
        assert(!r.appliedModalShown && !r.refreshCalled);
        assert(ec.ops.empty());

        // Signed Bank4Offset out of 16-bit step range [-163840..163835] mV rejected with 0 writes
        R8Tr5Mb2FirstRequest badOffReq;
        badOffReq.edits["lineEdit_20"] = "200000";
        assert(ctrl.applyFirst(badOffReq).error == -EINVAL);
        badOffReq.edits["lineEdit_20"] = "-200000";
        assert(ctrl.applyFirst(badOffReq).error == -EINVAL);
        assert(ec.ops.empty());

        // VDDIO (lineEdit_3) and Vcore1 (lineEdit_5) populated while lineEdit_2 is empty:
        // Safe blocks lineEdit_22/23; Replay lets them through!
        MockEcTransport ecBlk;
        MockClock clkBlk;
        R8Tr5Mb2FirstRequest blkReq;
        blkReq.edits["lineEdit_3"]  = "1350"; // (1350-245)/5 = 221
        blkReq.edits["lineEdit_5"]  = "1250"; // (1250-245)/5 = 201
        blkReq.edits["lineEdit_4"]  = "1850"; // positive 1.8VPLL -> 5
        blkReq.edits["lineEdit_12"] = "950";  // negative C1V0 -> ((1000-950)/5)|0x80 = 0x8a
        blkReq.edits["lineEdit_22"] = "-15";
        blkReq.edits["lineEdit_23"] = "25";
        R8Tr5Mb2Controller cSafeBlk(ecBlk, clkBlk, false, R8AmdExecMode::SafeHardwareWrite);
        const R8Tr5Mb2FirstResult rsBlk = cSafeBlk.applyFirst(blkReq);
        assert(rsBlk.error == 0 && rsBlk.fieldEvents.size() == 6u);
        assert(rsBlk.fieldEvents[0].control == "lineEdit_3" && rsBlk.fieldEvents[0].encodedValue == 221u);
        assert(rsBlk.fieldEvents[1].control == "lineEdit_5" && rsBlk.fieldEvents[1].encodedValue == 201u);
        assert(rsBlk.fieldEvents[2].control == "lineEdit_4" && rsBlk.fieldEvents[2].encodedValue == 5u);
        assert(rsBlk.fieldEvents[3].control == "lineEdit_12" && rsBlk.fieldEvents[3].encodedValue == 0x8au);
        assert(rsBlk.fieldEvents[4].control == "lineEdit_22" && rsBlk.fieldEvents[4].blocked &&
               rsBlk.fieldEvents[4].blocker == "lineEdit_3");
        assert(rsBlk.fieldEvents[5].control == "lineEdit_23" && rsBlk.fieldEvents[5].blocked &&
               rsBlk.fieldEvents[5].blocker == "lineEdit_5");

        MockEcTransport ecRepBlk;
        MockClock clkRepBlk;
        R8Tr5Mb2Controller cRepBlk(ecRepBlk, clkRepBlk, false, R8AmdExecMode::FaithfulElfReplay);
        const R8Tr5Mb2FirstResult rrBlk = cRepBlk.applyFirst(blkReq);
        assert(rrBlk.error == 0);
        assert(rrBlk.fieldEvents[4].control == "lineEdit_22" && !rrBlk.fieldEvents[4].blocked);
        assert(rrBlk.fieldEvents[5].control == "lineEdit_23" && !rrBlk.fieldEvents[5].blocked);

        // EC write timeout aborts SafeHardwareWrite (no Applied! modal) vs Replay still shows Applied!
        MockEcTransport ecFail;
        MockClock clkFail;
        ecFail.failOnWriteIndex = 2;
        R8Tr5Mb2Controller cFailSafe(ecFail, clkFail, false, R8AmdExecMode::SafeHardwareWrite);
        const R8Tr5Mb2FirstResult rfSafe = cFailSafe.applyFirst(blkReq);
        assert(rfSafe.error == -ETIMEDOUT && !rfSafe.appliedModalShown && !rfSafe.refreshCalled);

        MockEcTransport ecFailRep;
        MockClock clkFailRep;
        ecFailRep.failOnWriteIndex = 2;
        R8Tr5Mb2Controller cFailRep(ecFailRep, clkFailRep, false, R8AmdExecMode::FaithfulElfReplay);
        const R8Tr5Mb2FirstResult rfRep = cFailRep.applyFirst(blkReq);
        assert(rfRep.error == 0 && rfRep.appliedModalShown && rfRep.refreshCalled);
    }

    // 2c. pushButton_2: probe_6c=0 (0x88/0xa0) vs probe_6c=1 (0xac/0xb0), CSWTCH.283 LUT, startEc resumeError
    {
        assert(r8Tr5LoadlineWordCswtch283(0) == 0xc8e1u);
        assert(r8Tr5LoadlineWordCswtch283(1) == 0xc8e1u);
        assert(r8Tr5LoadlineWordCswtch283(2) == 0xc8c3u);
        assert(r8Tr5LoadlineWordCswtch283(3) == 0xc8a7u);
        assert(r8Tr5LoadlineWordCswtch283(4) == 0xc88cu);
        assert(r8Tr5LoadlineWordCswtch283(5) == 0xc870u);
        assert(r8Tr5LoadlineWordCswtch283(6) == 0xc835u);
        assert(r8Tr5LoadlineWordCswtch283(7) == 0xc81cu);
        assert(r8Tr5LoadlineWordCswtch283(8) == 0xc801u);
        assert(r8Tr5LoadlineWordCswtch283(9) == 0xc8e1u);

        MockEcTransport ec0;
        MockClock clk0;
        R8Tr5Mb2Controller c0(ec0, clk0, false, R8AmdExecMode::SafeHardwareWrite);
        const R8Tr5Mb2SecondResult r0 = c0.applySecond("2", "8");
        assert(r0.error == 0 && r0.resumeError == 0);
        assert(r0.addresses[0] == 0x88u && r0.addresses[1] == 0xa0u);
        assert(r0.fieldEvents.size() == 2u);
        assert(r0.fieldEvents[0].encodedValue == 0xc8c3u);
        assert(r0.fieldEvents[1].encodedValue == 0xc801u);
        assert(ec0.stopCount == 2u && ec0.startCount == 2u && !ec0.stopped);

        MockEcTransport ec1;
        MockClock clk1;
        R8Tr5Mb2Controller c1(ec1, clk1, true, R8AmdExecMode::SafeHardwareWrite);
        const R8Tr5Mb2SecondResult r1 = c1.applySecond("5", "");
        assert(r1.error == 0);
        assert(r1.addresses[0] == 0xacu && r1.addresses[1] == 0xb0u);
        assert(r1.fieldEvents.size() == 1u && r1.fieldEvents[0].encodedValue == 0xc870u);
        assert(ec1.stopCount == 1u && ec1.startCount == 1u);

        // Resume error propagation: startEc failure must NEVER be masked!
        MockEcTransport ecResume;
        MockClock clkResume;
        ecResume.startEcFailCode = -ETIMEDOUT;
        R8Tr5Mb2Controller cResume(ecResume, clkResume, false, R8AmdExecMode::SafeHardwareWrite);
        const R8Tr5Mb2SecondResult rResume = cResume.applySecond("4", "");
        assert(rResume.resumeError == -ETIMEDOUT);
        assert(rResume.error == -ETIMEDOUT);
        assert(!rResume.appliedModalShown && !rResume.refreshCalled);

        // Invalid level rejected in SafeHardwareWrite with 0 bus writes
        MockEcTransport ecBad;
        MockClock clkBad;
        R8Tr5Mb2Controller cBad(ecBad, clkBad, false, R8AmdExecMode::SafeHardwareWrite);
        assert(cBad.applySecond("9", "1").error == -EINVAL);
        assert(ecBad.ops.empty());
    }
}

// ---------------------------------------------------------------------------
// Group 3: WRX90E rw_ecram Write UI (Legacy-Replay vs Safe-Mode Live)
// ---------------------------------------------------------------------------
void testWrx90RwEcramWriteUi() {
    // 3a. Empty short-circuit widget order: Offset -> Value -> Bank
    {
        MockEcTransport ec;
        R8RwEcramController ctrl(ec, R8AmdExecMode::FaithfulElfReplay);
        R8RwEcramState st = ctrl.state();
        st.firstValueArmed = false;
        st.offsetU32 = 0x42u;
        ctrl.setState(st);

        const R8RwEcramWriteResult rOff = ctrl.clickWrite("", "ab", "0");
        assert(rOff.emptyShortCircuitWidget == "lineEdit");
        assert(rOff.modalIsWarning && rOff.modalTitle == "Error" && rOff.modalText == "Nothing to Write!");
        assert(!rOff.ecWriteIssued && !rOff.timerDisconnected);
        assert(!rOff.stateAfter.firstValueArmed && rOff.stateAfter.offsetU32 == 0x42u);

        const R8RwEcramWriteResult rVal = ctrl.clickWrite("10", "", "0");
        assert(rVal.emptyShortCircuitWidget == "lineEdit_2" && !rVal.ecWriteIssued);

        const R8RwEcramWriteResult rBank = ctrl.clickWrite("10", "ab", "");
        assert(rBank.emptyShortCircuitWidget == "lineEdit_3" && !rBank.ecWriteIssued);
        assert(ec.ops.empty());
    }

    // 3b. FaithfulElfReplay: silent ok-ignored hex, truncation, cached_bank untouched, first_value_armed re-arm
    {
        MockEcTransport ec;
        R8RwEcramController ctrl(ec, R8AmdExecMode::FaithfulElfReplay);
        R8RwEcramState st = ctrl.state();
        st.firstValueArmed = false;
        st.cachedBank = 0;
        ctrl.setState(st);

        const R8RwEcramWriteResult r1 = ctrl.clickWrite("6e", "ab", "3");
        assert(r1.error == 0 && r1.ecWriteIssued);
        assert(r1.timerDisconnected && r1.timerReconnected && r1.timerRestartedMs == 2000u);
        assert(!r1.immediateRefreshCalled);
        assert(r1.wireBank == 0x03u && r1.wireOffset == 0x6eu && r1.wireValue == 0xabu);
        assert(ec.peek(3, 0x6e) == 0xabu);
        assert(r1.stateAfter.cachedBank == 0); // NOT synced in legacy ELF!
        assert(r1.stateAfter.firstValueArmed); // Re-armed!
        assert(r1.modalTitle == "Write" && r1.modalText == "Applied!");

        // Next 2000ms refreshit() tick clobbers lineEdit_2 with cell 0x00 hex!
        std::string lineEdit2 = "ab";
        assert(ctrl.simulateRefreshTick(0x5cu, lineEdit2));
        assert(lineEdit2 == "5c");
        assert(!ctrl.state().firstValueArmed);

        // Invalid hex "ZZ" -> ok==false, silently writes 0x00; overflow "0x123" -> truncates to 0x23
        const R8RwEcramWriteResult r2 = ctrl.clickWrite("0x123", "ZZ", "-1");
        assert(r2.ecWriteIssued);
        assert(r2.offsetHexOk && r2.parsedOffsetU32 == 0x123u && r2.wireOffset == 0x23u);
        assert(!r2.valueHexOk && r2.wireValue == 0x00u);
        assert(!r2.bankHexOk && r2.wireBank == 0x00u);
        assert(ec.peek(0x00, 0x23) == 0x00u);
    }

    // 3c. SafeHardwareWrite: strict hex validation [0x00..0xFF], authorization gate, cached_bank sync, timeout error
    {
        MockEcTransport ec;
        R8RwEcramController ctrl(ec, R8AmdExecMode::SafeHardwareWrite, 0x0f);

        // Authorization gate
        assert(ctrl.clickWrite("0x6e", "0xab", "0x03", false).error == -EACCES);
        assert(ec.ops.empty());

        // Invalid hex / negatives / >0xFF / bank>maxBank rejected with -EINVAL and 0 writes
        assert(ctrl.clickWrite("ZZ", "0xab", "0x03", true).error == -EINVAL);
        assert(ctrl.clickWrite("0x6e", "-1", "0x03", true).error == -EINVAL);
        assert(ctrl.clickWrite("0x100", "0xab", "0x03", true).error == -EINVAL);
        assert(ctrl.clickWrite("0x6e", "0x123", "0x03", true).error == -EINVAL);
        assert(ctrl.clickWrite("0x6e", "0xab", "0x10", true).error == -EINVAL); // > maxBank 0x0f
        assert(ec.ops.empty());

        // Valid Safe write syncs cached_bank and does NOT arm first_value_armed
        const R8RwEcramWriteResult rOk = ctrl.clickWrite("0x6e", "0xab", "0x03", true);
        assert(rOk.error == 0 && rOk.ecWriteIssued);
        assert(ec.peek(3, 0x6e) == 0xabu);
        assert(rOk.stateAfter.cachedBank == 3);
        assert(!rOk.stateAfter.firstValueArmed);
        std::string lineEdit2 = "0xab";
        assert(!ctrl.simulateRefreshTick(0x99u, lineEdit2)); // NOT clobbered!
        assert(lineEdit2 == "0xab");

        // Timeout fault injection: reports error (NEVER "Applied!"), reconnects timer, preserves cached_bank
        ec.writeFailCode = -ETIMEDOUT;
        const R8RwEcramWriteResult rTo = ctrl.clickWrite("0x70", "0x55", "0x04", true);
        assert(rTo.error == -ETIMEDOUT);
        assert(rTo.modalIsWarning && rTo.modalTitle == "Error" && rTo.modalText != "Applied!");
        assert(rTo.timerReconnected && rTo.timerRestartedMs == 2000u);
        assert(rTo.stateAfter.cachedBank == 3); // Unchanged on failure
    }
}

// ---------------------------------------------------------------------------
// Group 4: WRX90E mbec-1405/* Firmware-Open Boundaries (4 Items)
// ---------------------------------------------------------------------------
void testWrx90Mbec1405Boundaries() {
    const std::vector<R8Mbec1405BoundaryRecord> &recs = r8Wrx90Mbec1405Boundaries();
    assert(recs.size() == 4u);
    assert(recs[0].gapId == "mbec-1405/callers");
    assert(recs[1].gapId == "mbec-1405/pin");
    assert(recs[2].gapId == "mbec-1405/selector");
    assert(recs[3].gapId == "mbec-1405/timer");
    for (std::size_t i = 0; i < recs.size(); ++i) {
        assert(!recs[i].resolved);
        assert(!recs[i].newElfEvidenceAdded);
        assert(!recs[i].externalCapsulePresent);
        assert(!recs[i].physicalPinAndUnitVerified);
        assert(!recs[i].timerClockHzVerified);
        assert(!recs[i].normalCallersVerified);
        assert(!recs[i].selector9d79CallerVerified);
    }
}

// ---------------------------------------------------------------------------
// Group 5: TRX50 tr5_mb Fallback (12 Fields + Enable + 3 Click Paths)
// ---------------------------------------------------------------------------
void testTr5MbFallbackAllPaths() {
    // 5a. vrm1928/vrm1929 negative offset encoding: ELF log2 quirk vs Safe 2's complement
    assert(r8EncodeTr5AuxOffsetWord(-39.0625, R8AmdExecMode::FaithfulElfReplay) == 0x000au);
    assert(r8EncodeTr5AuxOffsetWord(-39.0625, R8AmdExecMode::SafeHardwareWrite) == 0xfff6u);
    assert(r8EncodeTr5AuxOffsetWord(39.0625, R8AmdExecMode::FaithfulElfReplay) == 0x000au);
    assert(r8EncodeTr5AuxOffsetWord(39.0625, R8AmdExecMode::SafeHardwareWrite) == 0x000au);

    // 5b. Click Path 1 (pushButton): probe_6c=0 vs probe_6c=1
    {
        MockEcTransport ec;
        MockFchSmbus fchSmb;
        MockLowLevelBus bus;
        ec.seed(2, 0x5c, 0xffu);
        ec.seed(2, 0x5d, 0x00u);

        R8Tr5MbFallbackConfig cfg;
        cfg.probe6c = true;
        cfg.probe88 = false; // fallback 0x84
        cfg.probeA0 = false; // fallback 0x90
        cfg.mode = R8AmdExecMode::SafeHardwareWrite;

        R8Tr5MbFirstRequest req;
        req.enableChecked = true;
        req.edits["lineEdit"]    = "1200"; // primary 0x84 vrm192c wr_vcore
        req.edits["lineEdit_2"]  = "";     // empty so Soc Offset executes
        req.edits["lineEdit_3"]  = "";     // empty so Misc Offset executes
        req.edits["lineEdit_5"]  = "1150"; // secondary 0x90 vrm192c wr_vcore
        req.edits["lineEdit_7"]  = "1250"; // vrm1928(0x40) page 1 reg 0x21 = 320
        req.edits["lineEdit_4"]  = "1820"; // 1.8VPLL -> 2
        req.edits["lineEdit_12"] = "980";  // C1V0 -> ((1000-980)/5)|0x80 = 0x84
        req.edits["lineEdit_17"] = "2500"; // TMC -> 400 = 0x0190
        req.edits["lineEdit_21"] = "-40";  // Safe: vrm1928(0x40) page 0 reg 0x23 = 0xfff6 (-10)
        req.edits["lineEdit_22"] = "-40";  // Safe: third(0x6c) page 1 reg 0x23 = 0xfff6 (-10)
        req.edits["lineEdit_23"] = "10";   // Safe: blocked by lineEdit_5!

        R8Tr5MbFallbackController ctrl(ec, fchSmb, bus, cfg);
        const R8Tr5MbFirstResult r = ctrl.applyFirst(req);
        assert(r.error == 0 && r.resumeError == 0);
        assert(r.primaryAddr == 0x84u && r.secondaryAddr == 0x90u);
        assert(r.appliedModalShown && r.refreshCalled);
        assert(ec.stopCount == ec.startCount && !ec.stopped);
        assert(ec.peek(3, 0x6e) == 0x01u && ec.peek(3, 0x6f) == 0x90u);
        assert(r.enable5cAfter == 0xfdu && r.enable5dAfter == 0x08u);
        // Check FCH SMBus writes: MC Volt (p1, 0x21=320) and Soc Offset (p0, 0x23=0xfff6)
        assert(fchSmb.writes.size() == 4u);
        assert(!fchSmb.writes[0].isWord && fchSmb.writes[0].addr == 0x40u && fchSmb.writes[0].value == 1u);
        assert(fchSmb.writes[1].isWord && fchSmb.writes[1].cmd == 0x21u && fchSmb.writes[1].value == 320u);
        assert(!fchSmb.writes[2].isWord && fchSmb.writes[2].addr == 0x40u && fchSmb.writes[2].value == 0u);
        assert(fchSmb.writes[3].isWord && fchSmb.writes[3].cmd == 0x23u && fchSmb.writes[3].value == 0xfff6u);
        // Check Core1 Offset blocked by lineEdit_5 in Safe mode
        assert(r.fieldEvents.back().control == "lineEdit_23" && r.fieldEvents.back().blocked &&
               r.fieldEvents.back().blocker == "lineEdit_5");

        // Replay parity on probe_6c=1: Soc Offset hits page 1 with log2 bug (0x000a), Misc Offset hits page 0!
        MockEcTransport ecRep;
        MockFchSmbus fchRep;
        MockLowLevelBus busRep;
        cfg.mode = R8AmdExecMode::FaithfulElfReplay;
        R8Tr5MbFallbackController ctrlRep(ecRep, fchRep, busRep, cfg);
        const R8Tr5MbFirstResult rRep = ctrlRep.applyFirst(req);
        assert(rRep.error == 0);
        assert(fchRep.writes.size() == 4u);
        assert(fchRep.writes[2].value == 1u);      // Replay quirk: page 1 instead of page 0!
        assert(fchRep.writes[3].value == 0x000au); // Replay quirk: double-negation log2 bug!
        // Core1 Offset NOT blocked in Replay because lineEdit_2 (VSOC) was empty!
        assert(rRep.fieldEvents.back().control == "lineEdit_23" && !rRep.fieldEvents.back().blocked);

        // probe_6c=0 first Apply: VSOC -> primary p1, VDDIO -> secondary p1, offsets -> vrm192c p0/p1, FCH SMBus failure check
        MockEcTransport ec0;
        MockFchSmbus fch0;
        MockLowLevelBus bus0;
        R8Tr5MbFallbackConfig cfg0;
        cfg0.probe6c = false;
        cfg0.probe88 = true;
        cfg0.probeA0 = true;
        cfg0.mode = R8AmdExecMode::SafeHardwareWrite;
        R8Tr5MbFirstRequest req0;
        req0.edits["lineEdit"]    = "0";    // vrm192c zero -> 0x00000001
        req0.edits["lineEdit_2"]  = "1050"; // primary p1
        req0.edits["lineEdit_3"]  = "1200"; // secondary p1
        req0.edits["lineEdit_5"]  = "1100"; // secondary p0
        req0.edits["lineEdit_7"]  = "1000"; // vrm1928(0x40) p1 = 256
        req0.enableChecked = false;
        R8Tr5MbFallbackController ctrl0(ec0, fch0, bus0, cfg0);
        const R8Tr5MbFirstResult r0 = ctrl0.applyFirst(req0);
        assert(r0.error == 0 && r0.fieldEvents.size() == 5u);
        assert(r0.fieldEvents[1].target == "primary vrm192c(0x88)::wr_vcore2");
        assert(r0.fieldEvents[2].target == "secondary vrm192c(0xa0)::wr_vcore2");
        assert(fch0.writes.size() == 2u && fch0.writes[1].value == 256u);
        assert(ec0.stopCount == 4u && ec0.startCount == 4u);

        // FCH SMBus fault propagation in SafeHardwareWrite
        fch0.failCode = -EIO;
        assert(ctrl0.applyFirst(req0).error == -EIO);

        // Regression: verify all 3 vrm192c::wr_32bit_addr_block (0xce / 0xde) unlock/config writes
        // before 0xcd on BOTH page 0 (wr_vcore) and page 1 (wr_vcore2)!
        {
            MockEcTransport ecWire;
            MockFchSmbus fchWire;
            MockLowLevelBus busWire;
            R8Tr5MbFallbackConfig cfgWire;
            cfgWire.probe6c = false;
            cfgWire.mode = R8AmdExecMode::SafeHardwareWrite;
            R8Tr5MbFirstRequest reqWire;
            reqWire.edits["lineEdit"]   = "1200"; // page 0 wr_vcore
            reqWire.edits["lineEdit_2"] = "1100"; // page 1 wr_vcore2
            R8Tr5MbFallbackController ctrlWire(ecWire, fchWire, busWire, cfgWire);
            assert(ctrlWire.applyFirst(reqWire).error == 0);
            // Collect bank-0 EC-SMBus block triggers (EC[0,0]==0x0a) along with cmd (EC[0,3]) & 4B payload (EC[0,4..7])
            struct BlockRec { std::uint8_t cmd; std::uint32_t word; };
            std::vector<BlockRec> blocks;
            std::uint8_t curCmd = 0;
            std::uint8_t curBuf[4] = {0, 0, 0, 0};
            for (std::size_t i = 0; i < ecWire.ops.size(); ++i) {
                const EcOp &op = ecWire.ops[i];
                if (!op.write || op.bank != 0u) continue;
                if (op.offset == 0x03u) curCmd = op.value;
                else if (op.offset >= 0x04u && op.offset <= 0x07u) curBuf[op.offset - 4u] = op.value;
                else if (op.offset == 0x00u && op.value == 0x0au) {
                    const std::uint32_t w = static_cast<std::uint32_t>(curBuf[0]) |
                                            (static_cast<std::uint32_t>(curBuf[1]) << 8) |
                                            (static_cast<std::uint32_t>(curBuf[2]) << 16) |
                                            (static_cast<std::uint32_t>(curBuf[3]) << 24);
                    blocks.push_back({curCmd, w});
                }
            }
            // Each wr_vcore/wr_vcore2 emits 3x(0xce, 0xde) + 2x(0xcd) = 8 blocks -> 16 total!
            assert(blocks.size() == 16u);
            for (std::size_t railIdx = 0; railIdx < 2u; ++railIdx) {
                const std::size_t base = railIdx * 8u;
                assert(blocks[base + 0].cmd == 0xceu && blocks[base + 0].word == 0x2005dd30u);
                assert(blocks[base + 1].cmd == 0xdeu && blocks[base + 1].word == 0x01041303u);
                assert(blocks[base + 2].cmd == 0xceu && blocks[base + 2].word == 0x70005004u);
                assert(blocks[base + 3].cmd == 0xdeu && blocks[base + 3].word == 0x00000003u);
                assert(blocks[base + 4].cmd == 0xceu && blocks[base + 4].word == 0x70005404u);
                assert(blocks[base + 5].cmd == 0xdeu && blocks[base + 5].word == 0x00000003u);
                assert(blocks[base + 6].cmd == 0xcdu);
                assert(blocks[base + 7].cmd == 0xcdu && blocks[base + 7].word == 0x00000000u);
            }
        }

        // Regression: SafeHardwareWrite rejects signed offset bit-width overflow with -EINVAL and 0 writes!
        {
            MockEcTransport ecBnd;
            MockFchSmbus fchBnd;
            MockLowLevelBus busBnd;
            R8Tr5MbFallbackConfig cfgBnd;
            cfgBnd.probe6c = false;
            cfgBnd.mode = R8AmdExecMode::SafeHardwareWrite;
            R8Tr5MbFallbackController ctrlBnd(ecBnd, fchBnd, busBnd, cfgBnd);
            R8Tr5MbFirstRequest ovfVrm192c;
            ovfVrm192c.edits["lineEdit_20"] = "+15000"; // exceeds 12-bit signed [-10240..10235] mV
            assert(ctrlBnd.applyFirst(ovfVrm192c).error == -EINVAL);
            ovfVrm192c.edits["lineEdit_20"] = "-10245";
            assert(ctrlBnd.applyFirst(ovfVrm192c).error == -EINVAL);
            assert(ecBnd.ops.empty() && fchBnd.writes.empty());

            cfgBnd.probe6c = true;
            R8Tr5MbFallbackController ctrlBnd6c(ecBnd, fchBnd, busBnd, cfgBnd);
            R8Tr5MbFirstRequest ovfAux;
            ovfAux.edits["lineEdit_21"] = "150000"; // exceeds int16_t * 3.90625 mV
            assert(ctrlBnd6c.applyFirst(ovfAux).error == -EINVAL);
            ovfAux.edits.clear();
            ovfAux.edits["lineEdit_22"] = "-150000";
            assert(ctrlBnd6c.applyFirst(ovfAux).error == -EINVAL);
            assert(ecBnd.ops.empty() && fchBnd.writes.empty());
        }
    }

    // 5c. Click Path 2 (pushButton_2): CRITICAL lineEdit_15 -> lineEdit_13 legacy bug parity vs Safe fix!
    {
        R8Tr5MbSecondRequest req;
        req.edits["lineEdit_8"]  = "2";   // VCore0 LL -> 0xc8c3
        req.edits["lineEdit_9"]  = "4";   // VSOC LL -> 0xc88c (p6c=0) or 0xc84d (p6c=1)
        req.edits["lineEdit_10"] = "500"; // VCore OCP -> 0x01f4
        req.edits["lineEdit_11"] = "300"; // VSOC OCP -> 0x012c
        req.edits["lineEdit_13"] = "3";   // VCore1 LL -> 0xc8a7
        req.edits["lineEdit_14"] = "450"; // VCore1 OCP -> 0x01c2
        req.edits["lineEdit_15"] = "7";   // VDDIO LL -> 0xc81c (Safe) vs reads lineEdit_13=3 -> 0xc8a7 (Replay!)
        req.edits["lineEdit_18"] = "250"; // VDDIO OCP -> 0x00fa

        // probe_6c=0, Replay: reproduces lineEdit_15 -> lineEdit_13 bug + fixed 0x88/0xa0!
        MockEcTransport ecRep;
        MockFchSmbus fchRep;
        MockLowLevelBus busRep;
        R8Tr5MbFallbackConfig cfgRep;
        cfgRep.probe6c = false;
        cfgRep.probe88 = false;
        cfgRep.probeA0 = false;
        cfgRep.mode = R8AmdExecMode::FaithfulElfReplay;
        R8Tr5MbFallbackController ctrlRep(ecRep, fchRep, busRep, cfgRep);
        const R8Tr5MbSecondResult rRep = ctrlRep.applySecond(req);
        assert(rRep.error == 0);
        assert(rRep.v0AddrUsed == 0x88u && rRep.v1AddrUsed == 0xa0u);
        assert(rRep.legacyLineEdit15BugTriggered);
        assert(rRep.fieldEvents.size() == 8u);
        assert(rRep.fieldEvents[4].control == "lineEdit_13" && rRep.fieldEvents[4].encodedValue == 0xc8a7u);
        assert(rRep.fieldEvents[6].control == "lineEdit_15" && rRep.fieldEvents[6].encodedValue == 0xc8a7u); // BUG REPRODUCED!

        // probe_6c=0, Safe: fixes lineEdit_15 to read lineEdit_15 (7 -> 0xc81c) + uses probed 0x84/0x90!
        MockEcTransport ecSafe;
        MockFchSmbus fchSafe;
        MockLowLevelBus busSafe;
        R8Tr5MbFallbackConfig cfgSafe = cfgRep;
        cfgSafe.mode = R8AmdExecMode::SafeHardwareWrite;
        R8Tr5MbFallbackController ctrlSafe(ecSafe, fchSafe, busSafe, cfgSafe);
        const R8Tr5MbSecondResult rSafe = ctrlSafe.applySecond(req);
        assert(rSafe.error == 0);
        assert(rSafe.v0AddrUsed == 0x84u && rSafe.v1AddrUsed == 0x90u);
        assert(!rSafe.legacyLineEdit15BugTriggered);
        assert(rSafe.fieldEvents[6].control == "lineEdit_15" && rSafe.fieldEvents[6].encodedValue == 0xc81cu); // FIXED!
        assert(ecSafe.stopCount == 8u && ecSafe.startCount == 8u && !ecSafe.stopped);

        // probe_6c=1, Safe: VSOC LL uses vrm1928 CSWTCH.14322 (lvl 4 -> 0xc84d), VDDIO LL uses vrm1929 (lvl 7 -> 0xc826)
        MockEcTransport ec6c;
        MockFchSmbus fch6c;
        MockLowLevelBus bus6c;
        R8Tr5MbFallbackConfig cfg6c;
        cfg6c.probe6c = true;
        cfg6c.vrmParentTr5LlFlag = false;
        cfg6c.mode = R8AmdExecMode::SafeHardwareWrite;
        R8Tr5MbFallbackController ctrl6c(ec6c, fch6c, bus6c, cfg6c);
        const R8Tr5MbSecondResult r6c = ctrl6c.applySecond(req);
        assert(r6c.error == 0);
        assert(!r6c.legacyLineEdit15BugTriggered);
        assert(r6c.fieldEvents[1].encodedValue == 0xc84du); // vrm1928 lvl 4
        assert(r6c.fieldEvents[6].encodedValue == 0xc826u); // vrm1929 lvl 7
        assert(fch6c.writes.size() == 4u); // VSOC LL + VSOC OCP (2 ops each)

        // probe_6c=1 with vrmParentTr5LlFlag=true uses CSWTCH.283 on vrm1929 (lvl 7 -> 0xc81c)
        cfg6c.vrmParentTr5LlFlag = true;
        R8Tr5MbFallbackController ctrl6cTr5(ec6c, fch6c, bus6c, cfg6c);
        assert(ctrl6cTr5.applySecond(req).fieldEvents[6].encodedValue == 0xc81cu);

        // AMD OCP >= 0x80000000 overflow quirk (Replay writes 0; Safe rejects with -EINVAL)
        R8Tr5MbSecondRequest ocpOverflowReq;
        ocpOverflowReq.edits["lineEdit_11"] = "2147483648";
        assert(ctrl6cTr5.applySecond(ocpOverflowReq).error == -EINVAL);
        cfg6c.mode = R8AmdExecMode::FaithfulElfReplay;
        MockFchSmbus fchOv;
        R8Tr5MbFallbackController ctrl6cOv(ec6c, fchOv, bus6c, cfg6c);
        const R8Tr5MbSecondResult rOv = ctrl6cOv.applySecond(ocpOverflowReq);
        assert(rOv.error == 0 && rOv.fieldEvents[0].encodedValue == 0u);
    }

    // 5d. Click Path 3 (pushButton_7): Internal FCH MMIO (probe_d2=0)
    {
        MockEcTransport ec;
        MockFchSmbus fchSmb;
        MockLowLevelBus bus;
        R8Tr5MbFallbackConfig cfg;
        cfg.probeD2 = false;
        cfg.mode = R8AmdExecMode::SafeHardwareWrite;
        bus.mem[cfg.fchMiscBase + 0x08u] = 0x00000001u;
        bus.mem[cfg.fchMiscBase + 0x10u] = 0x00000000u;
        bus.mem[cfg.fchMiscBase + 0x40u] = 0x00000000u;

        R8Tr5MbFallbackController ctrl(ec, fchSmb, bus, cfg);
        // Safe mode rejects empty or <=0 CLK1 with 0 writes
        assert(ctrl.applyBclk("", "").error == -EINVAL);
        assert(ctrl.applyBclk("0", "").error == -EINVAL);
        assert(ctrl.applyBclk("-100", "").error == -EINVAL);
        assert(bus.memWrites.empty());

        // 100.25 MHz -> whole=100, idx=(100-96)^4 = 0, frac=0.25*16 = 4
        const R8Tr5MbBclkResult r100 = ctrl.applyBclk("100.25", "");
        assert(r100.error == 0 && !r100.usedExternalClockGen);
        assert(!r100.appliedModalShown && !r100.refreshCalled);
        assert(r100.fchProgrammed);
        assert((r100.fchReg08After & 1u) == 0u);
        assert(((r100.fchReg10After >> 4) & 0x1ffu) == 0u);
        assert(((r100.fchReg10After >> 25) & 0xfu) == 4u);
        assert((r100.fchReg40After & (1u << 25)) != 0u);
        assert((r100.fchReg40After & (1u << 30)) != 0u);

        // Clamp bounds check: 160.5 -> whole clamped to 151 -> idx=(151-96)^4=55^4=51, frac=8
        const R8Tr5MbBclkResult rClamp = ctrl.applyBclk("160.5", "");
        assert(rClamp.error == 0);
        assert(((rClamp.fchReg10After >> 4) & 0x1ffu) == 51u);
        assert(((rClamp.fchReg10After >> 25) & 0xfu) == 8u);

        // Clamp lower bound & Replay empty "" -> 0.0 -> clamped to 96 (idx = 0^4 = 4)
        const R8Tr5MbBclkResult rLow = ctrl.applyBclk("90.5", "");
        assert(rLow.error == 0 && ((rLow.fchReg10After >> 4) & 0x1ffu) == 4u);
        cfg.mode = R8AmdExecMode::FaithfulElfReplay;
        R8Tr5MbFallbackController ctrlRepFch(ec, fchSmb, bus, cfg);
        const R8Tr5MbBclkResult rEmpty = ctrlRepFch.applyBclk("", "");
        assert(rEmpty.error == 0 && ((rEmpty.fchReg10After >> 4) & 0x1ffu) == 4u);
    }

    // 5e. Click Path 3 (pushButton_7): External Clockgen 0xd2 + SMN Scratch0/Scratch1 + strap
    {
        MockEcTransport ec;
        MockFchSmbus fchSmb;
        MockLowLevelBus bus;
        R8Tr5MbFallbackConfig cfg;
        cfg.probeD2 = true;
        cfg.mode = R8AmdExecMode::SafeHardwareWrite;
        bus.smn[0x13b00068u] = 0x4d432710u; // "MC"
        bus.smn[0x13b0006cu] = 0x42432710u; // "BC"
        bus.mem[cfg.fchMiscBase + 0xacu] = 0u; // strap == 0

        R8Tr5MbFallbackController ctrl(ec, fchSmb, bus, cfg);
        const R8Tr5MbBclkResult r0 = ctrl.applyBclk("100.0", "");
        assert(r0.error == 0 && r0.usedExternalClockGen);
        assert(!r0.appliedModalShown && !r0.refreshCalled);
        assert(r0.fd1Written && !r0.fd0Written);
        assert(r0.fd1Packet[0] == 100u); // 10000 / 100 = 100
        assert(r0.scratch0Written && r0.scratch1Written);
        assert(r0.scratch0Word == 0x4d432710u);
        assert(r0.scratch1Word == 0x42432710u);

        // strap == 1 + d1_6="102.5" -> Scratch0 gets CLK1 (101.0 -> 0x2774), Scratch1 gets CLK0 (102.5 -> 0x280a)
        bus.mem[cfg.fchMiscBase + 0xacu] = static_cast<std::uint64_t>(1u) << 23;
        const R8Tr5MbBclkResult r1 = ctrl.applyBclk("101.0", "102.5");
        assert(r1.error == 0 && r1.fd1Written && r1.fd0Written);
        assert(r1.strapValue == 1u);
        assert(r1.scratch0Word == 0x4d432774u);
        assert(r1.scratch1Word == 0x4243280au);

        // EC-SMBus timeout aborts cleanly in Safe mode
        MockEcTransport ecTo;
        for (int i = 0; i < 60; ++i) ecTo.status01Queue.push_back(0x00u);
        R8Tr5MbFallbackController ctrlTo(ecTo, fchSmb, bus, cfg);
        assert(ctrlTo.applyBclk("100.0", "").error == -ETIMEDOUT);
    }
}

// ---------------------------------------------------------------------------
// Group 6: X870E Granite Ridge PM Raw Audit (301 Common + 30 Array Rows + Integrity)
// ---------------------------------------------------------------------------
void testX870eGranitePmRawAudit() {
    // 6a. Exact 0x620105 (1828 B) and 0x620205 (2452 B) partition & NaN/Inf preservation
    const std::uint32_t versions[2] = {0x620105u, 0x620205u};
    const std::size_t sizes[2] = {1828u, 2452u};

    for (int v = 0; v < 2; ++v) {
        std::vector<std::uint8_t> buf(sizes[v], 0u);
        // Seed finite floats across common and array regions
        writeLe32(buf, 2u * 4u, floatBits(170.5f));     // r7-raw word 2
        writeLe32(buf, 19u * 4u, floatBits(1.25f));     // unit-anchored word 19
        writeLe32(buf, 259u * 4u, floatBits(42.25f));   // known-raw word 259
        writeLe32(buf, 288u * 4u, 0x12345678u);         // u32 counter word 288
        writeLe32(buf, 294u * 4u, floatBits(3.5f));     // service reply word 294
        writeLe32(buf, 295u * 4u, 0x20204341u);         // "AC  "
        // Inject NaN (qNaN & sNaN) and +/-Inf into unlabelled, traced-raw, and array words!
        writeLe32(buf, 0u * 4u, 0x7fc01234u);           // qNaN in unlabelled word 0
        writeLe32(buf, 270u * 4u, 0x7f800001u);         // sNaN in r7-raw word 270
        writeLe32(buf, 272u * 4u, 0xff800000u);         // -Inf in r7-raw word 272
        const unsigned core0Slot0Off = amdGranitePmCoreWordOffset(v == 1 ? 2u : 1u, 0u, 0u);
        writeLe32(buf, core0Slot0Off, 0x7f800000u);     // +Inf in core row 0 slot 0
        const unsigned target8Slot0Off = amdGranitePmTargetWordOffset(v == 1 ? 2u : 1u, 8u, 0u);
        writeLe32(buf, target8Slot0Off, floatBits(12.75f));

        const GranitePmRawAudit audit = classifyGranitePmRawAudit(buf, versions[v]);
        assert(audit.error == -EDOM);
        assert(audit.nonFiniteWordCount == 4u);

        // Exact partition assertions
        assert(audit.commonWordCount == 301u);
        assert(audit.unitAnchoredCommonCount == 41u);
        assert(audit.tracedUncalibratedCommonCount == 19u);
        assert(audit.r7RawCommonCount == 13u);
        assert(audit.knownRawCommonCount == 6u);
        assert(audit.unlabelledCommonCount == 241u);
        assert(audit.unitAnchoredCommonCount + audit.tracedUncalibratedCommonCount +
               audit.unlabelledCommonCount == 301u);
        assert(audit.arrayRowCount == 30u);
        assert(audit.unitAnchoredArrayRowCount == 22u);
        assert(audit.tracedUncalibratedArrayRowCount == 8u);
        assert(audit.unitAnchoredArrayRowCount + audit.tracedUncalibratedArrayRowCount == 30u);

        // HARD INTEGRITY INVARIANTS (MUST NEVER BE TRUE!)
        assert(!audit.sameBootVerified);
        assert(!audit.mp5CommitVerified);
        assert(!audit.physicalCoreBindingVerified);
        assert(!audit.physicalUnitVerified);
        assert(!audit.runtimeWriteEnabled);
        assert(!audit.hardwareAccessed);
        assert(!audit.has620105InElf);
        assert(!audit.has620205InElf);
        assert(!audit.newElfGraniteLabelsAdded);

        // Verify NaN/Inf exact raw bit preservation & -EDOM
        assert(audit.commonWords[0].error == -EDOM && audit.commonWords[0].raw == 0x7fc01234u &&
               audit.commonWords[0].rawHex == "0x7fc01234");
        assert(audit.commonWords[270].error == -EDOM && audit.commonWords[270].raw == 0x7f800001u);
        assert(audit.commonWords[272].error == -EDOM && audit.commonWords[272].raw == 0xff800000u);
        assert(audit.arrayRows[0].slots[0].error == -EDOM && audit.arrayRows[0].slots[0].raw == 0x7f800000u);

        // Verify finite values survived alongside NaN/Inf
        assert(audit.commonWords[2].error == 0 && std::fabs(audit.commonWords[2].value - 170.5) < 1e-6);
        assert(audit.commonWords[288].error == 0 && audit.commonWords[288].raw == 0x12345678u);
        assert(audit.arrayRows[18 + 8].slots[0].error == 0 &&
               std::fabs(audit.arrayRows[18 + 8].slots[0].value - 12.75) < 1e-6);

        // Verify ALL 19 traced-uncalibrated common gap IDs and ALL 8 array gap IDs explicitly
        const unsigned r7Idx[13] = {2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 63, 270, 272};
        for (std::size_t i = 0; i < 13u; ++i) {
            const GranitePmCommonAuditEntry &e = audit.commonWords[r7Idx[i]];
            assert(e.classification == GranitePmWordClass::TracedUncalibratedRaw);
            assert(e.gapId == "granite/pm/common/" + std::to_string(r7Idx[i]));
            assert(e.gapGroup == "granite-common-r7-raw");
            assert(!e.calibrated && e.unit == "unverified");
        }
        const unsigned knownIdx[6] = {259, 260, 261, 262, 269, 294};
        for (std::size_t i = 0; i < 6u; ++i) {
            const GranitePmCommonAuditEntry &e = audit.commonWords[knownIdx[i]];
            assert(e.classification == GranitePmWordClass::TracedUncalibratedRaw);
            assert(e.gapId == "granite/pm/common/" + std::to_string(knownIdx[i]));
            assert(e.gapGroup == "granite-common-known-raw");
            assert(!e.calibrated && e.unit == "unverified");
        }
        // Verify exact 241 unlabelled common word ranges
        const std::pair<unsigned, unsigned> unlabelledRanges[9] = {
            {0, 1}, {12, 18}, {20, 47}, {65, 66}, {87, 258}, {263, 268}, {273, 287}, {290, 293}, {296, 300}
        };
        unsigned unlabelledChecked = 0;
        for (std::size_t r = 0; r < 9u; ++r) {
            for (unsigned idx = unlabelledRanges[r].first; idx <= unlabelledRanges[r].second; ++idx) {
                const GranitePmCommonAuditEntry &e = audit.commonWords[idx];
                assert(e.classification == GranitePmWordClass::UnlabelledRawWord);
                assert(!e.calibrated && e.unit == "unverified" && !e.newElfLabelPresent);
                ++unlabelledChecked;
            }
        }
        assert(unlabelledChecked == 241u);
        // Verify all 8 traced-uncalibrated array rows
        const unsigned rawCoreRows[3] = {0, 4, 12};
        for (std::size_t i = 0; i < 3u; ++i) {
            const GranitePmArrayRowAuditEntry &r = audit.arrayRows[rawCoreRows[i]];
            assert(!r.isTarget && r.classification == GranitePmWordClass::TracedUncalibratedRaw);
            assert(r.gapId == "granite/pm/core/" + std::to_string(rawCoreRows[i]));
            assert(!r.calibrated && r.unit == "unverified");
        }
        const unsigned rawTargetRows[5] = {0, 1, 2, 6, 8};
        for (std::size_t i = 0; i < 5u; ++i) {
            const GranitePmArrayRowAuditEntry &r = audit.arrayRows[18u + rawTargetRows[i]];
            assert(r.isTarget && r.classification == GranitePmWordClass::TracedUncalibratedRaw);
            assert(r.gapId == "granite/pm/target/" + std::to_string(rawTargetRows[i]));
            assert(!r.calibrated && r.unit == "unverified");
        }

        // Verify EVERY traced-uncalibrated and unlabelled word/row enforces calibrated=false & unit="unverified"
        for (std::size_t i = 0; i < audit.commonWords.size(); ++i) {
            const GranitePmCommonAuditEntry &e = audit.commonWords[i];
            assert(!e.calibrated);
            assert(!e.physicalUnitVerified);
            assert(!e.newElfLabelPresent);
            if (e.classification != GranitePmWordClass::CalibratedFirmwareUnit) {
                assert(e.unit == "unverified");
            }
        }
        for (std::size_t i = 0; i < audit.arrayRows.size(); ++i) {
            const GranitePmArrayRowAuditEntry &r = audit.arrayRows[i];
            assert(!r.calibrated);
            assert(!r.physicalUnitVerified);
            assert(!r.newElfLabelPresent);
            if (r.classification != GranitePmWordClass::CalibratedFirmwareUnit) {
                assert(r.unit == "unverified");
            }
        }

        // Verify 4 x-unknown open boundaries
        assert(audit.openBoundaries.size() == 4u);
        assert(audit.openBoundaries[0].gapId == "granite/mp5-commit");
        assert(audit.openBoundaries[1].gapId == "granite/physical-core");
        assert(audit.openBoundaries[2].gapId == "granite/runtime-calibration");
        assert(audit.openBoundaries[3].gapId == "granite/upstream-reply");
        for (std::size_t i = 0; i < audit.openBoundaries.size(); ++i) {
            assert(!audit.openBoundaries[i].resolved);
            assert(!audit.openBoundaries[i].sameBootVerified);
            assert(!audit.openBoundaries[i].mp5CommitVerified);
            assert(!audit.openBoundaries[i].physicalCoreBindingVerified);
            assert(!audit.openBoundaries[i].physicalUnitVerified);
            assert(!audit.openBoundaries[i].runtimeWriteEnabled);
        }

        // JSON integrity & parse verification
        const std::string json = granitePmRawAuditJson(audit);
        assert(json.find("\"same_boot_verified\":false") != std::string::npos);
        assert(json.find("\"mp5_commit_verified\":false") != std::string::npos);
        assert(json.find("\"physical_core_binding_verified\":false") != std::string::npos);
        assert(json.find("\"physical_unit_verified\":false") != std::string::npos);
        assert(json.find("\"runtime_write_enabled\":false") != std::string::npos);
        assert(json.find("\"same_boot_verified\":true") == std::string::npos);
        assert(json.find("\"mp5_commit_verified\":true") == std::string::npos);
        assert(json.find("\"raw\":\"0x7fc01234\",\"stored_value\":null") != std::string::npos);
        assert(json.find("\"upstream_producer_verified\":false") != std::string::npos);
        // Word 295 is non-float ASCII tag: stored_value must be null with ascii_tag="AC  ", never float garbage!
        assert(audit.commonWords[295].error == 0 && audit.commonWords[295].unit == "ascii");
        assert(json.find("\"index\":295,\"offset\":\"0x0000049c\",\"raw\":\"0x20204341\",\"stored_value\":null") != std::string::npos);
        assert(json.find("\"ascii_tag\":\"AC  \"") != std::string::npos);
        const capture_json::Json parsed = capture_json::Parser(json, 1048576u, 65536u).parse();
        assert(parsed.kind == capture_json::Json::Object);
        assert(parsed.at("same_boot_verified").text == "false");
        assert(parsed.at("mp5_commit_verified").text == "false");
    }

    // 6a2. Regression: Word 295 with NaN-like raw exponent (0xff) MUST NOT trigger -EDOM or nonFiniteWordCount
    {
        std::vector<std::uint8_t> cleanBuf(1828u, 0u);
        writeLe32(cleanBuf, 295u * 4u, 0x7fc04341u); // exponent 0xff in word 295 ASCII tag
        const GranitePmRawAudit a295 = classifyGranitePmRawAudit(cleanBuf, 0x620105u);
        assert(a295.error == 0 && a295.nonFiniteWordCount == 0u);
        assert(a295.commonWords[295].error == 0 && a295.commonWords[295].raw == 0x7fc04341u);
        const std::string j295 = granitePmRawAuditJson(a295);
        assert(j295.find("\"index\":295,\"offset\":\"0x0000049c\",\"raw\":\"0x7fc04341\",\"stored_value\":null") != std::string::npos);
        const capture_json::Json p295 = capture_json::Parser(j295, 1048576u, 65536u).parse();
        assert(p295.kind == capture_json::Json::Object);
    }

    // 6b. Reject invalid versions, wrong sizes, and BCLK scaling option
    {
        const std::vector<std::uint8_t> good1828(1828u, 0u);
        AmdPmOptions bclkOpts;
        bclkOpts.hasBclk = true;
        bclkOpts.bclkMHz = 100.0;
        assert(classifyGranitePmRawAudit(good1828, 0x620105u, bclkOpts).error == -ENOTSUP);
        assert(classifyGranitePmRawAudit(good1828, 0x620205u).error == -EMSGSIZE);
        assert(classifyGranitePmRawAudit(good1828, 0x620204u).error == -ENOTSUP);
        assert(classifyGranitePmRawAudit(good1828, 0x730204u).error == -ENOTSUP);
    }
}

// ---------------------------------------------------------------------------
// Group 7: Board Panel Registry Export (r8AmdGapsActions) & Capture Decoding
// ---------------------------------------------------------------------------
void testRegistryAndOfflineDecoders() {
    // Verify exact function-pointer compatibility with board_panel.cpp::findR8PanelAction
    using RegistryFn = PanelActionTable (*)();
    const RegistryFn fn = &r8AmdGapsActions;
    const PanelActionTable table = fn();
    assert(table.entries != nullptr && table.count == 14u);

    const std::pair<const char *, const char *> expected[14] = {
        {"wrx90e", "r8-tr5-mb2-first-apply"},
        {"trx50",  "r8-tr5-mb2-first-apply"},
        {"wrx90e", "r8-tr5-mb2-second-apply"},
        {"trx50",  "r8-tr5-mb2-second-apply"},
        {"wrx90e", "r8-rw-ecram-write"},
        {"wrx90e", "r8-mbec-1405-boundary"},
        {"tr5",    "r8-tr5-mb-first-apply"},
        {"trx50",  "r8-tr5-mb-first-apply"},
        {"tr5",    "r8-tr5-mb-second-apply"},
        {"trx50",  "r8-tr5-mb-second-apply"},
        {"tr5",    "r8-tr5-mb-bclk-apply"},
        {"trx50",  "r8-tr5-mb-bclk-apply"},
        {"x870e",  "r8-granite-pm-raw-audit"},
        {"x870e",  "r8-granite-x-unknown-boundary"}
    };
    for (std::size_t i = 0; i < 14u; ++i) {
        const PanelAction *act = findPanelActionInTable(table, expected[i].first, expected[i].second);
        assert(act != nullptr && act->decode != nullptr);
    }

    // Exercise rw_ecram capture decode via registry
    {
        const PanelAction *act = findPanelActionInTable(table, "wrx90e", "r8-rw-ecram-write");
        const capture_json::Json in = capture_json::Parser(
            "{\"mode\":\"safe\",\"authorized\":true,\"edits\":{\"lineEdit\":\"0x6e\",\"lineEdit_2\":\"0xab\",\"lineEdit_3\":\"0x03\"}}"
        ).parse();
        BoardPanelResult res;
        act->decode(in, res, nullptr);
        assert(res.error == 0 && res.panel == "rw_ecram");
    }

    // Exercise mbec-1405 boundary rejection of fabricated claims
    {
        const PanelAction *act = findPanelActionInTable(table, "wrx90e", "r8-mbec-1405-boundary");
        const capture_json::Json okIn = capture_json::Parser("{}").parse();
        BoardPanelResult res;
        act->decode(okIn, res, nullptr);
        assert(res.error == 0 && res.fields.size() == 6u);

        const capture_json::Json badIn = capture_json::Parser("{\"timer_clock_hz_verified\":true}").parse();
        bool threw = false;
        try {
            BoardPanelResult badRes;
            act->decode(badIn, badRes, nullptr);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
    }

    // Exercise tr5_mb second-apply capture decode (Replay reproduces lineEdit_15 bug; Safe fixes it)
    {
        const PanelAction *act = findPanelActionInTable(table, "tr5", "r8-tr5-mb-second-apply");
        const capture_json::Json repIn = capture_json::Parser(
            "{\"mode\":\"replay\",\"probe_6c\":false,\"edits\":{\"lineEdit_13\":\"3\",\"lineEdit_15\":\"7\"}}"
        ).parse();
        BoardPanelResult repRes;
        act->decode(repIn, repRes, nullptr);
        assert(repRes.error == 0 && repRes.fields[1].display == "true"); // bug triggered
        assert(repRes.fields[3].display == "0xc8a7");

        const capture_json::Json safeIn = capture_json::Parser(
            "{\"mode\":\"safe\",\"probe_6c\":false,\"edits\":{\"lineEdit_13\":\"3\",\"lineEdit_15\":\"7\"}}"
        ).parse();
        BoardPanelResult safeRes;
        act->decode(safeIn, safeRes, nullptr);
        assert(safeRes.error == 0 && safeRes.fields[1].display == "false"); // fixed
        assert(safeRes.fields[3].display == "0xc81c");
    }

    // Exercise Granite PM raw audit capture decode & mutation rejection of fabricated provenance
    {
        const PanelAction *act = findPanelActionInTable(table, "x870e", "r8-granite-pm-raw-audit");
        std::vector<std::uint8_t> tableBytes(1828u, 0u);
        writeLe32(tableBytes, 2u * 4u, floatBits(99.5f));
        const std::string payload = "{\"version\":\"0x00620105\",\"raw_hex\":\"" + toHexBytes(tableBytes) + "\"}";
        const capture_json::Json in = capture_json::Parser(payload, 65536u).parse();
        BoardPanelResult res;
        act->decode(in, res, nullptr);
        assert(res.error == 0 && res.panel == "x870e_granite_pm_raw_audit");

        // Reject fabricated same_boot_verified=true or mp5_commit_verified=true
        const std::string badPayload = "{\"version\":\"0x00620105\",\"same_boot_verified\":true,\"raw_hex\":\"" +
                                       toHexBytes(tableBytes) + "\"}";
        const capture_json::Json badIn = capture_json::Parser(badPayload, 65536u).parse();
        bool threw = false;
        try {
            BoardPanelResult badRes;
            act->decode(badIn, badRes, nullptr);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
    }

    // Exercise Granite x-unknown boundary decode & mutation rejection
    {
        const PanelAction *act = findPanelActionInTable(table, "x870e", "r8-granite-x-unknown-boundary");
        const capture_json::Json okIn = capture_json::Parser("{}").parse();
        BoardPanelResult res;
        act->decode(okIn, res, nullptr);
        assert(res.error == 0 && res.fields.size() == 9u);

        const capture_json::Json badIn = capture_json::Parser("{\"mp5_commit_verified\":true}").parse();
        bool threw = false;
        try {
            BoardPanelResult badRes;
            act->decode(badIn, badRes, nullptr);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
    }

    // Exercise remaining registry actions: tr5_mb2 first/second, tr5_mb first & bclk
    {
        const PanelAction *mb2First = findPanelActionInTable(table, "wrx90e", "r8-tr5-mb2-first-apply");
        const capture_json::Json in1 = capture_json::Parser(
            "{\"mode\":\"safe\",\"checked\":true,\"edits\":{\"lineEdit\":\"1200\",\"lineEdit_17\":\"2400\"}}"
        ).parse();
        BoardPanelResult r1;
        mb2First->decode(in1, r1, nullptr);
        assert(r1.error == 0 && r1.panel == "tr5_mb2");

        const PanelAction *mb2Second = findPanelActionInTable(table, "trx50", "r8-tr5-mb2-second-apply");
        const capture_json::Json in2 = capture_json::Parser(
            "{\"mode\":\"safe\",\"probe_6c\":true,\"edits\":{\"lineEdit_8\":\"4\"}}"
        ).parse();
        BoardPanelResult r2;
        mb2Second->decode(in2, r2, nullptr);
        assert(r2.error == 0 && r2.panel == "tr5_mb2");

        const PanelAction *mbFirst = findPanelActionInTable(table, "tr5", "r8-tr5-mb-first-apply");
        const capture_json::Json in3 = capture_json::Parser(
            "{\"mode\":\"safe\",\"probe_6c\":true,\"checked\":true,\"edits\":{\"lineEdit\":\"1200\",\"lineEdit_21\":\"-40\"}}"
        ).parse();
        BoardPanelResult r3;
        mbFirst->decode(in3, r3, nullptr);
        assert(r3.error == 0 && r3.panel == "tr5_mb");

        const PanelAction *mbBclk = findPanelActionInTable(table, "trx50", "r8-tr5-mb-bclk-apply");
        const capture_json::Json in4 = capture_json::Parser(
            "{\"mode\":\"safe\",\"probe_d2\":true,\"strap\":1,\"scratch0\":\"0x4d432710\",\"scratch1\":\"0x42432710\",\"edits\":{\"d1_5\":\"101.0\",\"d1_6\":\"102.5\"}}"
        ).parse();
        BoardPanelResult r4;
        mbBclk->decode(in4, r4, nullptr);
        assert(r4.error == 0 && r4.panel == "tr5_mb");
    }
}

CpuIdReply makeGapsVendorLeaf0(const char vendor[12]) {
    CpuIdReply r;
    r.words[0] = 0x16u;
    auto pack4 = [](const char *p) -> std::uint32_t {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 8) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 16) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(p[3])) << 24);
    };
    r.words[1] = pack4(vendor + 0);
    r.words[3] = pack4(vendor + 4);
    r.words[2] = pack4(vendor + 8);
    return r;
}

void testR16Tr5FallbackAmdOnlyEnodevGuards() {
    // 1. GenuineIntel refused with -ENODEV and ZERO EC/FCH-SMBus/MMIO/PCI ops across applyFirst/applySecond/applyBclk
    {
        MockLowLevelBus bus;
        bus.cpuidLeaf0 = makeGapsVendorLeaf0("GenuineIntel");
        MockEcTransport ec;
        MockFchSmbus fchSmb;
        R8Tr5MbFallbackConfig cfg;
        cfg.probe6c = true;
        cfg.probeD2 = false;
        cfg.mode = R8AmdExecMode::SafeHardwareWrite;

        R8Tr5MbFallbackController ctrl(ec, fchSmb, bus, cfg);

        R8Tr5MbFirstRequest r1;
        r1.edits["lineEdit"] = "1200";
        r1.edits["lineEdit_7"] = "1200";
        r1.enableChecked = true;
        const R8Tr5MbFirstResult res1 = ctrl.applyFirst(r1);
        assert(res1.error == -ENODEV && !res1.appliedModalShown && !res1.refreshCalled);

        R8Tr5MbSecondRequest r2;
        r2.edits["lineEdit_8"] = "4";
        r2.edits["lineEdit_9"] = "4";
        const R8Tr5MbSecondResult res2 = ctrl.applySecond(r2);
        assert(res2.error == -ENODEV && !res2.appliedModalShown && !res2.refreshCalled);

        const R8Tr5MbBclkResult res3 = ctrl.applyBclk("102.5", "");
        assert(res3.error == -ENODEV && !res3.fchProgrammed);

        cfg.probeD2 = true;
        R8Tr5MbFallbackController ctrlExt(ec, fchSmb, bus, cfg);
        const R8Tr5MbBclkResult res4 = ctrlExt.applyBclk("102.5", "101.0");
        assert(res4.error == -ENODEV && !res4.fd1Written);

        assert(ec.ops.empty() && ec.stopCount == 0 && ec.startCount == 0);
        assert(fchSmb.writes.empty());
        assert(bus.ioLog.empty() && bus.memWrites.empty() && bus.smnWrites.empty());
        assert(bus.memReadOps == 0u && bus.pciReadOps == 0u);
    }

    // 2. HygonGenuine host is ALLOWED for applyFirst/applySecond/applyBclk
    {
        MockLowLevelBus bus;
        bus.cpuidLeaf0 = makeGapsVendorLeaf0("HygonGenuine");
        MockEcTransport ec;
        MockFchSmbus fchSmb;
        R8Tr5MbFallbackConfig cfg;
        cfg.probe6c = false;
        cfg.probeD2 = false;
        cfg.mode = R8AmdExecMode::SafeHardwareWrite;

        R8Tr5MbFallbackController ctrl(ec, fchSmb, bus, cfg);

        R8Tr5MbFirstRequest r1;
        r1.edits["lineEdit_7"] = "1200";
        const R8Tr5MbFirstResult res1 = ctrl.applyFirst(r1);
        assert(res1.error == 0 && res1.appliedModalShown && !fchSmb.writes.empty());

        R8Tr5MbSecondRequest r2;
        r2.edits["lineEdit_8"] = "4";
        const R8Tr5MbSecondResult res2 = ctrl.applySecond(r2);
        assert(res2.error == 0 && res2.appliedModalShown);

        const R8Tr5MbBclkResult res3 = ctrl.applyBclk("102.5", "");
        assert(res3.error == 0 && res3.fchProgrammed);
    }
}

} // namespace

int main() {
    testDirectPortEcAndSmbus();
    testTr5Mb2Buttons();
    testWrx90RwEcramWriteUi();
    testWrx90Mbec1405Boundaries();
    testTr5MbFallbackAllPaths();
    testX870eGranitePmRawAudit();
    testRegistryAndOfflineDecoders();
    testR16Tr5FallbackAmdOnlyEnodevGuards();
    std::cout << "r8 amd gaps core: 8 scenario groups passed\n";
    return 0;
}
