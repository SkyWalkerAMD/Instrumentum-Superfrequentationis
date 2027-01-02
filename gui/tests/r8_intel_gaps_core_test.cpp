// SPDX-License-Identifier: GPL-2.0-only
#include "r8_intel_gaps.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;

namespace {

// ---------------------------------------------------------------------------
// Compact deterministic SHA-256 (FIPS 180-4) for byte-for-byte widget parity
// ---------------------------------------------------------------------------
std::string sha256Hex(const std::string &input) {
    static const std::uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    auto rotr = [](std::uint32_t x, unsigned n) -> std::uint32_t {
        return (x >> n) | (x << (32u - n));
    };
    std::vector<std::uint8_t> msg(input.begin(), input.end());
    const std::uint64_t bitLen = static_cast<std::uint64_t>(msg.size()) * 8u;
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) msg.push_back(0u);
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<std::uint8_t>((bitLen >> (i * 8)) & 0xffu));
    }
    std::uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    for (std::size_t off = 0; off < msg.size(); off += 64u) {
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(msg[off + i * 4]) << 24) |
                   (static_cast<std::uint32_t>(msg[off + i * 4 + 1]) << 16) |
                   (static_cast<std::uint32_t>(msg[off + i * 4 + 2]) << 8) |
                   static_cast<std::uint32_t>(msg[off + i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        std::uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    std::ostringstream os;
    os << std::hex << std::setfill('0');
    for (int i = 0; i < 8; ++i) os << std::setw(8) << h[i];
    return os.str();
}

// ---------------------------------------------------------------------------
// Deterministic Mock Transports (Zero Sleep, Zero OS/Hardware Calls)
// ---------------------------------------------------------------------------

class MockClock final : public R8Clock {
public:
    std::uint64_t now = 0;
    std::size_t delayCalls = 0;
    std::uint64_t totalDelayUs = 0;
    int forceDelayError = 0;
    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls;
        totalDelayUs += us;
        now += us;
        return forceDelayError;
    }
};

class MockEc final : public R8EcTransport {
public:
    std::size_t stopCount = 0;
    std::size_t startCount = 0;
    bool stopped = false;
    int failStop = 0;
    int failStart = 0;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> ecRam;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::vector<std::uint8_t>> i2cRegs;
    std::size_t i2cWriteCount = 0;
    std::vector<std::string> log;

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        out = ecRam[{bank, offset}];
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ecRam[{bank, offset}] = value;
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        out = static_cast<std::uint16_t>(ecRam[{bank, offset}]) |
              static_cast<std::uint16_t>(static_cast<std::uint16_t>(ecRam[{bank, static_cast<std::uint8_t>(offset + 1u)}]) << 8);
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        ecRam[{bank, offset}] = static_cast<std::uint8_t>(value & 0xffu);
        ecRam[{bank, static_cast<std::uint8_t>(offset + 1u)}] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
        return 0;
    }
    int stopEc() override {
        if (failStop != 0) return failStop;
        ++stopCount;
        stopped = true;
        log.push_back("stopEc");
        return 0;
    }
    int startEc() override {
        if (failStart != 0) return failStart;
        ++startCount;
        stopped = false;
        log.push_back("startEc");
        return 0;
    }
    int readEcI2c(std::uint8_t addr, std::uint8_t reg, std::uint8_t *buf, std::size_t len) override {
        const auto it = i2cRegs.find({addr, reg});
        if (it != i2cRegs.end() && it->second.size() >= len) {
            std::memcpy(buf, it->second.data(), len);
            return 0;
        }
        std::memset(buf, 0, len);
        return 0;
    }
    int writeEcI2c(std::uint8_t addr, std::uint8_t reg, const std::uint8_t *buf, std::size_t len) override {
        ++i2cWriteCount;
        i2cRegs[{addr, reg}] = std::vector<std::uint8_t>(buf, buf + len);
        return 0;
    }
};

class MockSmbus final : public R8SmbusI2cTransport {
public:
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> bytes;
    std::map<std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>, std::uint16_t> pagedWords;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::vector<std::uint8_t>> pagedBlocks;
    std::map<std::uint8_t, std::uint8_t> currentPage;
    std::vector<std::string> txLog;
    std::vector<std::pair<std::uint8_t, std::uint8_t>> readByteOrder;
    std::vector<std::tuple<std::uint8_t, std::uint8_t, std::uint8_t>> writeByteOrder;
    std::set<std::uint8_t> touchedAddresses;
    int failReadBlockAfter = -1; // >=0 triggers -EIO on that 0-based readBlock call
    int readBlockCount = 0;
    int failWriteAtCall = -1;
    int writeCallCount = 0;
    std::map<std::uint8_t, R8BusProbeStatus> probeOverrides;
    int probeErrorOverride = 0;
    unsigned probeCount = 0;

    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag) override {
        ++probeCount;
        if (diag) *diag = R8BusStatus{};
        const auto it = probeOverrides.find(address);
        if (it != probeOverrides.end()) {
            if (it->second == R8BusProbeStatus::BusError && diag) {
                diag->error = probeErrorOverride;
            }
            return it->second;
        }
        return R8BusProbeStatus::Hit;
    }
    int readByte(std::uint8_t address, std::uint8_t command, std::uint8_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        touchedAddresses.insert(address);
        readByteOrder.push_back({address, command});
        out = bytes[{address, command}];
        txLog.push_back("rb:" + std::to_string(address) + ":" + std::to_string(command));
        return 0;
    }
    int writeByte(std::uint8_t address, std::uint8_t command, std::uint8_t value, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (failWriteAtCall >= 0 && writeCallCount == failWriteAtCall) return -EIO;
        ++writeCallCount;
        touchedAddresses.insert(address);
        if (command == 0x00u) currentPage[address] = value;
        bytes[{address, command}] = value;
        writeByteOrder.push_back(std::make_tuple(address, command, value));
        txLog.push_back("wb:" + std::to_string(address) + ":" + std::to_string(command) + ":" + std::to_string(value));
        return 0;
    }
    int readWord(std::uint8_t address, std::uint8_t command, std::uint16_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        touchedAddresses.insert(address);
        const std::uint8_t pg = currentPage[address];
        out = pagedWords[std::make_tuple(address, pg, command)];
        txLog.push_back("rw:" + std::to_string(address) + ":p" + std::to_string(pg) + ":" + std::to_string(command));
        return 0;
    }
    int writeWord(std::uint8_t address, std::uint8_t command, std::uint16_t value, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (failWriteAtCall >= 0 && writeCallCount == failWriteAtCall) return -EIO;
        ++writeCallCount;
        touchedAddresses.insert(address);
        const std::uint8_t pg = currentPage[address];
        pagedWords[std::make_tuple(address, pg, command)] = value;
        txLog.push_back("ww:" + std::to_string(address) + ":p" + std::to_string(pg) + ":" + std::to_string(command) + ":" + std::to_string(value));
        return 0;
    }
    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
        (void)cmd; (void)cmdLen;
        if (diag) *diag = R8BusStatus{};
        touchedAddresses.insert(address);
        const int idx = readBlockCount++;
        if (failReadBlockAfter >= 0 && idx == failReadBlockAfter) {
            return -EIO; // simulates short <4B block reply
        }
        const std::uint8_t pg = currentPage[address];
        const auto it = pagedBlocks.find({address, pg});
        if (it != pagedBlocks.end() && it->second.size() >= outLen) {
            std::memcpy(out, it->second.data(), outLen);
        } else {
            std::memset(out, 0, outLen);
        }
        return 0;
    }
    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) override {
        (void)cmd; (void)cmdLen;
        if (diag) *diag = R8BusStatus{};
        if (failWriteAtCall >= 0 && writeCallCount == failWriteAtCall) return -EIO;
        ++writeCallCount;
        touchedAddresses.insert(address);
        const std::uint8_t pg = currentPage[address];
        if (dataLen >= 4u && data[0] == 1u) {
            pagedBlocks[{address, pg}] = std::vector<std::uint8_t>(data, data + dataLen);
        }
        txLog.push_back("wblk:" + std::to_string(address) + ":p" + std::to_string(pg));
        return 0;
    }
    int resetController() override { return 0; }
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    MockClock clk;
    std::map<std::uint64_t, std::uint64_t> mem;
    std::map<std::tuple<unsigned, unsigned, unsigned, std::uint16_t>, std::uint32_t> pci;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msr;
    // OCMB 0x150 backing store keyed by (cmd_params_without_rw_bit, cpu)
    std::map<std::uint32_t, std::uint32_t> ocmbRegs;
    std::uint32_t lastOcmbReplyLo = 0;
    std::uint32_t lastOcmbReplyHi = 0;
    bool ocmbStuckBusy = false;
    unsigned ocmbNvlRetryRemaining = 0;
    std::size_t ocmb150Reads = 0;
    std::size_t ocmb150Writes = 0;
    std::size_t totalMsrWrites = 0;
    std::size_t memReadCount = 0;
    std::size_t pciReadCount = 0;
    std::size_t pciWriteCount = 0;
    std::size_t msrReadCount = 0;
    std::size_t ioEcCount = 0;
    std::string cpuidVendor;
    std::uint32_t cpuidLeaf1Eax = 0u;
    std::uint32_t forceOcmbReadHi = 0u;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ocmbWriteHistory; // (eax, edx)
    std::vector<std::pair<std::uint32_t, std::uint64_t>> msrWriteHistory;  // (reg, val)
    std::vector<std::pair<std::uint64_t, std::uint64_t>> memWriteHistory;

    std::uint64_t msrAt(unsigned cpu, std::uint32_t reg) const {
        const auto it = msr.find({cpu, reg});
        return it != msr.end() ? it->second : 0u;
    }
    bool hasMsr(unsigned cpu, std::uint32_t reg) const {
        return msr.count({cpu, reg}) != 0u;
    }
    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { ++ioEcCount; out = 0; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { ++ioEcCount; return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { ++ioEcCount; out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { ++ioEcCount; return 0; }
    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        ++memReadCount;
        const auto it = mem.find(phys);
        out = (it != mem.end()) ? it->second : 0u;
        return 0;
    }
    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        mem[phys] = value;
        memWriteHistory.push_back({phys, value});
        return 0;
    }
    int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
        ++pciReadCount;
        const auto it = pci.find(std::make_tuple(b, d, f, off));
        out = (it != pci.end()) ? it->second : 0u;
        return 0;
    }
    int pciWrite(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t value) override {
        ++pciWriteCount;
        pci[std::make_tuple(b, d, f, off)] = value;
        return 0;
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        ++msrReadCount;
        if (reg == 0x150u) {
            ++ocmb150Reads;
            const std::uint32_t hi = ocmbStuckBusy ? (lastOcmbReplyHi | 0x80000000u) : lastOcmbReplyHi;
            out = (static_cast<std::uint64_t>(hi) << 32) | static_cast<std::uint64_t>(lastOcmbReplyLo);
            return 0;
        }
        const auto it = msr.find({cpu, reg});
        if (it != msr.end()) {
            out = it->second;
            return 0;
        }
        const auto it0 = msr.find({0u, reg});
        out = (it0 != msr.end()) ? it0->second : 0u;
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        ++totalMsrWrites;
        msrWriteHistory.push_back({reg, value});
        if (reg == 0x150u) {
            ++ocmb150Writes;
            const auto lo = static_cast<std::uint32_t>(value & 0xffffffffu);
            const auto hi = static_cast<std::uint32_t>((value >> 32) & 0xffffffffu);
            ocmbWriteHistory.push_back({lo, hi});
            const std::uint32_t cmd = hi & 0xffu;
            const std::uint32_t key = hi & 0x7fffff00u; // domain/idx/target/sagv
            const std::uint32_t slotKey = key | (cmd & 0xfeu); // pair read(even)/write(odd)
            if ((cmd & 1u) == 0u) {
                // OCMB READ (0x10, 0x14, 0x16, 0x18, 0x1e, 0x22, 0x05 handled below)
                lastOcmbReplyLo = ocmbRegs[slotKey];
                lastOcmbReplyHi = forceOcmbReadHi;
            } else if (cmd == 0x05u) {
                // OCMB BCLK probe (0x80000005)
                lastOcmbReplyLo = ocmbRegs[0x05u];
                lastOcmbReplyHi = 0u;
            } else {
                // OCMB WRITE (0x11, 0x15, 0x17, 0x19, 0x1f, 0x23, 0x1b, 0x25)
                ocmbRegs[slotKey] = lo;
                lastOcmbReplyLo = lo;
                if (cmd == 0x11u && ocmbNvlRetryRemaining > 0u) {
                    --ocmbNvlRetryRemaining;
                    lastOcmbReplyHi = 0x04u; // NVL/GNR-SP retry status
                } else {
                    lastOcmbReplyHi = 0u;
                }
            }
            return 0;
        }
        msr[{cpu, reg}] = value;
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        CpuIdReply r{};
        if (!cpuidVendor.empty() && leaf == 0u) {
            r.words[0] = 0x16u;
            std::uint32_t v[3] = {0u, 0u, 0u};
            const std::size_t n = cpuidVendor.size() < 12u ? cpuidVendor.size() : 12u;
            std::memcpy(v, cpuidVendor.data(), n);
            r.words[1] = v[0]; // EBX
            r.words[3] = v[1]; // EDX
            r.words[2] = v[2]; // ECX
        } else if (leaf == 1u && cpuidLeaf1Eax != 0u) {
            r.words[0] = cpuidLeaf1Eax;
        }
        return r;
    }
    R8Clock &clock() override { return clk; }
};

std::set<std::string> gVerifiedIds;
void markVerified(const std::string &id) { gVerifiedIds.insert(id); }

// ---------------------------------------------------------------------------
// Group 1: 117-Partial Catalog & PanelActionTable Offline Captures
// ---------------------------------------------------------------------------
void testCatalogAndRegistry() {
    const auto &cat = r8IntelPartialCatalog();
    assert(cat.size() == 117u);

    std::map<std::string, std::size_t> byPlatform;
    std::map<std::string, std::size_t> byGroup;
    std::set<std::string> uniqueIds;
    for (const auto &item : cat) {
        ++byPlatform[item.platform];
        ++byGroup[item.group];
        assert(uniqueIds.insert(item.id).second);
        assert(!item.windowsPeVerified);
    }
    assert(byPlatform["w790"] == 1u);
    assert(byPlatform["w890"] == 11u);
    assert(byPlatform["z790"] == 105u);
    assert(byGroup["w790-pushButton"] == 1u);
    assert(byGroup["w890-board-ec"] == 5u);
    assert(byGroup["w890-hidden-clock"] == 3u);
    assert(byGroup["w890-pushButton"] == 1u);
    assert(byGroup["w890-pushButton_2"] == 1u);
    assert(byGroup["w890-pushButton_3"] == 1u);
    assert(byGroup["adl-mmio-unmatched"] == 78u);
    assert(byGroup["adl-open"] == 2u);
    assert(byGroup["z790-intel-controls-clicks"] == 14u);
    assert(byGroup["intel-ctl-selector-other"] == 11u);

    const PanelActionTable tbl = r8IntelGapsActions();
    assert(tbl.entries != nullptr);
    assert(tbl.count == 7u);
    assert(findPanelActionInTable(tbl, "w790", "r8-mb-first-apply") != nullptr);
    assert(findPanelActionInTable(tbl, "w890", "r8-mb-ec-edits") != nullptr);
    assert(findPanelActionInTable(tbl, "w890", "r8-mb-hidden-clock") != nullptr);
    assert(findPanelActionInTable(tbl, "w890", "r8-mb-dis-ocp") != nullptr);
    assert(findPanelActionInTable(tbl, "z790", "r8-timings-adl-report") != nullptr);
    assert(findPanelActionInTable(tbl, "z790", "r8-adl-timings-windows-report") != nullptr);
    assert(findPanelActionInTable(tbl, "z790", "r8-intel-ctl-domain2") != nullptr);
    assert(findPanelActionInTable(tbl, "z790", "nonexistent") == nullptr);

    // Offline JSON capture decode smoke tests through PanelActionTable directly.
    {
        const auto *act = findPanelActionInTable(tbl, "w790", "r8-mb-first-apply");
        const auto json = capture_json::Parser(
            "{\"mode\":\"replay\",\"edits\":{\"lineEdit_6\":\"2100\",\"lineEdit_7\":\"1050\"}}").parse();
        BoardPanelResult r;
        r.board = "w790"; r.pciVendor = 0x8086; r.action = "r8-mb-first-apply";
        act->decode(json, r, nullptr);
        assert(r.panel == "w790_mb");
        bool sawHazard = false;
        for (const auto &f : r.fields) {
            if (f.control == "lineEdit_6_hazard") sawHazard = true;
        }
        assert(sawHazard);
    }
    {
        const auto *act = findPanelActionInTable(tbl, "w890", "r8-mb-ec-edits");
        const auto json = capture_json::Parser(
            "{\"mode\":\"safe\",\"edits\":{\"lineEdit_10\":\"2020\"}}").parse();
        BoardPanelResult r;
        r.board = "w890"; r.pciVendor = 0x8086; r.action = "r8-mb-ec-edits";
        act->decode(json, r, nullptr);
        assert(r.fields[0].display == "rejected");
    }
    {
        const auto *act = findPanelActionInTable(tbl, "z790", "r8-adl-timings-windows-report");
        const auto json = capture_json::Parser("{}").parse();
        BoardPanelResult r;
        r.board = "z790"; r.pciVendor = 0x8086; r.action = "r8-adl-timings-windows-report";
        act->decode(json, r, nullptr);
        assert(r.fields[1].display == "false");
    }
    {
        const auto *act = findPanelActionInTable(tbl, "z790", "r8-intel-ctl-domain2");
        const auto json = capture_json::Parser("{\"domain_2_index\":5,\"value\":\"55\"}").parse();
        BoardPanelResult r;
        r.board = "z790"; r.pciVendor = 0x8086; r.action = "r8-intel-ctl-domain2";
        act->decode(json, r, nullptr);
        assert(r.fields[1].visible == true);
        assert(r.fields[2].display == "skipped");
    }
}

// ---------------------------------------------------------------------------
// Group 2: W790 (w790_mb/pushButton -- 1 partial)
// ---------------------------------------------------------------------------
void testW790FirstApplyAndRefresh() {
    // 1. Full 8-rail sequential commit + interleaved refresh + residue tracking.
    {
        MockEc ec;
        MockSmbus smbus;
        auto b8 = [](unsigned v) -> std::uint8_t { return static_cast<std::uint8_t>(v); };
        // Seed MC_VCCD initial = 1200 mV -> code = (1200-1100)*4/5 = 80 -> 80<<6 = 5120
        smbus.pagedWords[std::make_tuple(b8(0xc4u), b8(0x20u), b8(0x4cu))] = static_cast<std::uint16_t>(80u << 6);
        // Seed clockgen 0xd2 fd1=100 MHz (int=100, frac=0) & fd0=100 MHz
        ec.i2cRegs[{b8(0xd2u), b8(0xf0u)}] = {100u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        ec.i2cRegs[{b8(0xd2u), b8(0xe0u)}] = {100u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        // Seed LL/OCP readbacks with distinct values to prove interleaved QLabel mapping
        smbus.pagedWords[std::make_tuple(b8(0xbeu), b8(0x00u), b8(0x28u))] = 101u; // VCore LL -> label_24
        smbus.pagedWords[std::make_tuple(b8(0xbeu), b8(0x01u), b8(0x28u))] = 102u; // FIVRA LL -> label_25
        smbus.pagedWords[std::make_tuple(b8(0xbeu), b8(0x00u), b8(0x46u))] = 201u; // VCore OCP -> label_26
        smbus.pagedWords[std::make_tuple(b8(0xbeu), b8(0x01u), b8(0x46u))] = 202u; // FIVRA OCP -> label_27
        smbus.pagedWords[std::make_tuple(b8(0xbcu), b8(0x00u), b8(0x28u))] = 103u; // FAON LL -> label_44
        smbus.pagedWords[std::make_tuple(b8(0xbcu), b8(0x01u), b8(0x28u))] = 104u; // EHV LL -> label_45
        smbus.pagedWords[std::make_tuple(b8(0xbcu), b8(0x00u), b8(0x46u))] = 203u; // FAON OCP -> label_46
        smbus.pagedWords[std::make_tuple(b8(0xbcu), b8(0x01u), b8(0x46u))] = 204u; // EHV OCP -> label_47

        W790FirstApplyState state;
        W790FirstApplyEdits edits;
        edits.lineEdit   = "1800";
        edits.lineEdit_2 = "1850";
        edits.lineEdit_3 = "1050";
        edits.lineEdit_4 = "1900";
        edits.lineEdit_5 = "1220"; // +20 mV -> steps 1210, 1220
        edits.lineEdit_6 = "920";  // 820 + 100 -> 0x0a
        edits.lineEdit_7 = "1000"; // 1050 - 50 -> 0x85
        edits.lineEdit_8 = "1120"; // 1020 + 100 -> 0x0a

        const auto r = executeW790FirstApply(ec, smbus, state, edits, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && r.resumeError == 0 && !r.ecGateLeaked);
        assert(!ec.stopped && ec.stopCount == ec.startCount);
        assert(r.dialogShown && r.dialogTitle == "Write" && r.dialogBody == "Applied!");
        assert(r.committedControls.size() == 8u);
        assert(r.committedControls[0] == "lineEdit" && r.committedControls[4] == "lineEdit_5" &&
               r.committedControls[7] == "lineEdit_8");
        assert(r.mcVccdRampSteps.size() == 2u && r.mcVccdRampSteps[0] == 1210 && r.mcVccdRampSteps[1] == 1220);

        // Verify refresh read 3 EC rails FIRST (0x22:1, 0x22:2, 0x22:3) and published 16 interleaved labels.
        assert(smbus.readByteOrder.size() == 3u);
        assert(smbus.readByteOrder[0] == std::make_pair(std::uint8_t(0x22u), std::uint8_t(0x01u)));
        assert(smbus.readByteOrder[1] == std::make_pair(std::uint8_t(0x22u), std::uint8_t(0x02u)));
        assert(smbus.readByteOrder[2] == std::make_pair(std::uint8_t(0x22u), std::uint8_t(0x03u)));
        assert(r.refreshResult.clocksUpdated && r.refreshResult.d1_5Display == "100" && r.refreshResult.d1_6Display == "100");
        assert(r.refreshResult.labelsUpdated == 16u);
        assert(r.refreshResult.labels[5].control == "label_24" && r.refreshResult.labels[5].value == 101);
        assert(r.refreshResult.labels[6].control == "label_25" && r.refreshResult.labels[6].value == 102);
        assert(r.refreshResult.labels[7].control == "label_26" && r.refreshResult.labels[7].value == 201);
        assert(r.refreshResult.labels[8].control == "label_27" && r.refreshResult.labels[8].value == 202);
        assert(r.refreshResult.labels[9].control == "label_44" && r.refreshResult.labels[9].value == 103);
        assert(r.refreshResult.labels[10].control == "label_45" && r.refreshResult.labels[10].value == 104);
        assert(r.refreshResult.labels[11].control == "label_46" && r.refreshResult.labels[11].value == 203);
        assert(r.refreshResult.labels[12].control == "label_47" && r.refreshResult.labels[12].value == 204);
        assert(r.refreshResult.labels[13].control == "label_13" && r.refreshResult.labels[13].value == 920);
        assert(r.refreshResult.labels[14].control == "label_14" && r.refreshResult.labels[14].value == 1000);
        assert(r.refreshResult.labels[15].control == "label_16" && r.refreshResult.labels[15].value == 1120);

        // 2nd click with empty inputs: edit-box residue is silently re-applied!
        W790FirstApplyEdits emptyEdits;
        const auto r2 = executeW790FirstApply(ec, smbus, state, emptyEdits, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r2.error == 0);
        assert(r2.residueReappliedControls.size() == 8u);
        assert(r2.mcVccdRampSteps.empty()); // cur == target (1220 == 1220) -> 0 ramp writes!
    }

    // 2. MC_VCCD non-multiple +/-10 mV ramp: FaithfulElfReplay overshoots vs SafeHardwareWrite clamps final step.
    {
        MockEc ec;
        MockSmbus smbus;
        auto b8 = [](unsigned v) -> std::uint8_t { return static_cast<std::uint8_t>(v); };
        smbus.pagedWords[std::make_tuple(b8(0xc4u), b8(0x20u), b8(0x4cu))] = 0u; // 1100 mV
        W790FirstApplyState st1, st2;
        W790FirstApplyEdits ed;
        ed.lineEdit_5 = "1105";
        const auto rep = executeW790FirstApply(ec, smbus, st1, ed, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rep.mcVccdRampSteps.size() == 1u && rep.mcVccdRampSteps[0] == 1110); // overshoot by +5 mV!

        smbus.pagedWords[std::make_tuple(b8(0xc4u), b8(0x20u), b8(0x4cu))] = 0u; // reset 1100 mV
        const auto safe = executeW790FirstApply(ec, smbus, st2, ed, R8IntelExecutionMode::SafeHardwareWrite);
        assert(safe.error == 0 && safe.mcVccdRampSteps.size() == 1u && safe.mcVccdRampSteps[0] == 1105);

        // Downward non-multiple: 1200 -> 1185
        smbus.pagedWords[std::make_tuple(b8(0xc4u), b8(0x20u), b8(0x4cu))] = static_cast<std::uint16_t>(80u << 6);
        W790FirstApplyState st3, st4;
        W790FirstApplyEdits edDown;
        edDown.lineEdit_5 = "1185";
        const auto repDown = executeW790FirstApply(ec, smbus, st3, edDown, R8IntelExecutionMode::FaithfulElfReplay);
        assert(repDown.mcVccdRampSteps.size() == 2u && repDown.mcVccdRampSteps[0] == 1190 && repDown.mcVccdRampSteps[1] == 1180);

        smbus.pagedWords[std::make_tuple(b8(0xc4u), b8(0x20u), b8(0x4cu))] = static_cast<std::uint16_t>(80u << 6);
        const auto safeDown = executeW790FirstApply(ec, smbus, st4, edDown, R8IntelExecutionMode::SafeHardwareWrite);
        assert(safeDown.mcVccdRampSteps.size() == 2u && safeDown.mcVccdRampSteps[0] == 1190 && safeDown.mcVccdRampSteps[1] == 1185);
    }

    // 3. Polarity flip at >= 2100/2330/2300 mV on 0x22:{1,2,3}.
    {
        const auto flip0 = encodeW790BoardEcRail(0u, "2100", R8IntelExecutionMode::FaithfulElfReplay);
        assert(flip0.error == 0 && flip0.polarityFlipHazard && flip0.wireByte == 0x80u && flip0.decodedBackMv == 820);
        const auto flip1 = encodeW790BoardEcRail(1u, "2330", R8IntelExecutionMode::FaithfulElfReplay);
        assert(flip1.error == 0 && flip1.polarityFlipHazard && flip1.wireByte == 0x80u && flip1.decodedBackMv == 1050);
        const auto flip2 = encodeW790BoardEcRail(2u, "2300", R8IntelExecutionMode::FaithfulElfReplay);
        assert(flip2.error == 0 && flip2.polarityFlipHazard && flip2.wireByte == 0x80u && flip2.decodedBackMv == 1020);

        // SafeHardwareWrite rejects ALL three with -EINVAL and issues 0 bus writes!
        assert(encodeW790BoardEcRail(0u, "2100", R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        assert(encodeW790BoardEcRail(1u, "2330", R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        assert(encodeW790BoardEcRail(2u, "2300", R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        assert(encodeW790BoardEcRail(0u, "2090", R8IntelExecutionMode::SafeHardwareWrite).wireByte == 0x7fu);
        assert(encodeW790BoardEcRail(1u, "2320", R8IntelExecutionMode::SafeHardwareWrite).wireByte == 0x7fu);
        assert(encodeW790BoardEcRail(2u, "2290", R8IntelExecutionMode::SafeHardwareWrite).wireByte == 0x7fu);

        MockEc ec; MockSmbus smbus; W790FirstApplyState st;
        W790FirstApplyEdits badEdits;
        badEdits.lineEdit = "1800";
        badEdits.lineEdit_6 = "2100";
        const auto rej = executeW790FirstApply(ec, smbus, st, badEdits, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rej.error == -EINVAL && smbus.writeCallCount == 0 && !rej.dialogShown);
    }

    // 4. Short-read (<4B) abort during refresh: FaithfulElfReplay leaks EC gate vs SafeHardwareWrite RAII never leaks!
    {
        MockEc ecRep; MockSmbus smbRep;
        smbRep.failReadBlockAfter = 0; // fails on very first vrm152c::rd_vcore (index 3 after 3 EC reads!)
        const auto rRep = executeW790Refresh(ecRep, smbRep, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rRep.error == -EIO);
        assert(rRep.hardwareReadsCompleted == 3u); // 3 EC reads ran FIRST!
        assert(rRep.abortedAtReadIndex == 3);
        assert(rRep.ecGateLeaked && ecRep.stopped && ecRep.stopCount == 1u && ecRep.startCount == 0u);
        assert(rRep.labelsUpdated == 0u && !rRep.clocksUpdated);

        MockEc ecSafe; MockSmbus smbSafe;
        smbSafe.failReadBlockAfter = 0;
        const auto rSafe = executeW790Refresh(ecSafe, smbSafe, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rSafe.error == -EIO && rSafe.resumeError == 0);
        assert(!rSafe.ecGateLeaked && !ecSafe.stopped && ecSafe.stopCount == 1u && ecSafe.startCount == 1u);
        assert(rSafe.labelsUpdated == 0u && !rSafe.clocksUpdated);

        // Also test resumeError propagation when startEc() itself fails!
        MockEc ecFailResume; MockSmbus smbFailResume;
        ecFailResume.failStart = -ETIMEDOUT;
        smbFailResume.failReadBlockAfter = 0;
        const auto rRes = executeW790Refresh(ecFailResume, smbFailResume, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rRes.error == -EIO && rRes.resumeError == -ETIMEDOUT);
    }

    // 5. Optional 0xc4 (MC_VCCD) graceful handling in SafeHardwareWrite (Miss -> N/A, BusError -> -EIO, Replay untouched).
    {
        auto b8 = [](unsigned v) -> std::uint8_t { return static_cast<std::uint8_t>(v); };
        MockEc ecMiss; MockSmbus smbMiss;
        smbMiss.probeOverrides[0xc4u] = R8BusProbeStatus::Miss;
        ecMiss.i2cRegs[{b8(0xd2u), b8(0xf0u)}] = {100u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        ecMiss.i2cRegs[{b8(0xd2u), b8(0xe0u)}] = {100u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
        smbMiss.pagedWords[std::make_tuple(b8(0xbeu), b8(0x00u), b8(0x28u))] = 111u;
        smbMiss.bytes[{b8(0x22u), b8(0x01u)}] = 0x0au; // 820 + 100 = 920

        const auto rMiss = executeW790Refresh(ecMiss, smbMiss, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rMiss.error == 0 && rMiss.resumeError == 0 && !rMiss.ecGateLeaked);
        assert(!rMiss.mcVccdPresent);
        assert(rMiss.clocksUpdated && rMiss.labelsUpdated == 16u && rMiss.labels.size() == 16u);
        assert(rMiss.labels[4].control == "label_12" && rMiss.labels[4].name == "MC_VCCD");
        assert(!rMiss.labels[4].available && rMiss.labels[4].value == 0 && rMiss.labels[4].display == "N/A");
        // All other 15 labels stay available at their exact Phase 3 indices!
        for (std::size_t i = 0u; i < rMiss.labels.size(); ++i) {
            if (i != 4u) assert(rMiss.labels[i].available);
        }
        assert(rMiss.labels[5].control == "label_24" && rMiss.labels[5].value == 111);
        assert(rMiss.labels[13].control == "label_13" && rMiss.labels[13].value == 920);
        // Zero writes or reads sent to unpopulated 0xc4!
        assert(smbMiss.touchedAddresses.count(0xc4u) == 0u);
        assert(!ecMiss.stopped && ecMiss.stopCount == ecMiss.startCount);

        // BusError on 0xc4 probe MUST fail closed with -EIO and 0 labels updated!
        MockEc ecBusErr; MockSmbus smbBusErr;
        smbBusErr.probeOverrides[0xc4u] = R8BusProbeStatus::BusError;
        const auto rBusErr = executeW790Refresh(ecBusErr, smbBusErr, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rBusErr.error == -EIO && rBusErr.abortedAtReadIndex == 7);
        assert(rBusErr.labelsUpdated == 0u && !rBusErr.clocksUpdated);
        assert(smbBusErr.touchedAddresses.count(0xc4u) == 0u);

        // FaithfulElfReplay stays completely untouched (ignores probeAddress, touches 0xc4 normally).
        MockEc ecRep; MockSmbus smbRep;
        smbRep.probeOverrides[0xc4u] = R8BusProbeStatus::Miss;
        const auto rRep = executeW790Refresh(ecRep, smbRep, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rRep.error == 0 && rRep.mcVccdPresent && rRep.labelsUpdated == 16u);
        assert(rRep.labels[4].available && rRep.labels[4].display != "N/A");
        assert(smbRep.probeCount == 0u && smbRep.touchedAddresses.count(0xc4u) == 1u);
    }

    markVerified("w790_mb/pushButton");
}

// ---------------------------------------------------------------------------
// Group 3: W890 (11 partials: 5 EC + 3 hidden clock + 3 Apply/Dis OCP)
// ---------------------------------------------------------------------------
void testW890AllElevenPartials() {
    // 1. All 5 direct EC edits (swapped SMBus map, upper clamps, 7-bit wrap hazards).
    const auto &specs = w890EcRailSpecs();
    assert(specs.size() == 5u);
    assert(specs[0].smbusAddr == 0x22u && specs[0].command == 0x02u); // PCH_V082
    assert(specs[1].smbusAddr == 0x22u && specs[1].command == 0x01u); // PCH_V105
    assert(specs[2].smbusAddr == 0x20u && specs[2].command == 0x03u); // VNN Main
    assert(specs[3].smbusAddr == 0x20u && specs[3].command == 0x02u); // CPU 3.3V
    assert(specs[4].smbusAddr == 0x20u && specs[4].command == 0x01u); // PCH_V18A

    const std::array<std::uint8_t, 5> expectedClampedBytes{{0x62u, 0x4bu, 0x4eu, 0x5au, 0x64u}};
    for (unsigned i = 0; i < 5u; ++i) {
        const auto over = encodeW890BoardEcRail(i, "9999", R8IntelExecutionMode::FaithfulElfReplay);
        assert(over.error == 0 && over.clampedUpper && over.wireByte == expectedClampedBytes[i]);
        const auto overSafe = encodeW890BoardEcRail(i, "9999", R8IntelExecutionMode::SafeHardwareWrite);
        assert(overSafe.error == 0 && overSafe.clampedUpper && overSafe.wireByte == expectedClampedBytes[i]);
        markVerified(specs[i].partialId);
    }

    // Wrap hazards on lineEdit_10 (<=2020) and lineEdit_11 (<=520).
    {
        const auto w10_2020 = encodeW890BoardEcRail(3u, "2020", R8IntelExecutionMode::FaithfulElfReplay);
        assert(w10_2020.wrapHazard && w10_2020.wireByte == 0x80u && w10_2020.decodedBackMv == 3300);
        const auto w10_0 = encodeW890BoardEcRail(3u, "0", R8IntelExecutionMode::FaithfulElfReplay);
        assert(w10_0.wrapHazard && w10_0.wireByte == 0xcau && w10_0.decodedBackMv == 2560);
        const auto w10_740 = encodeW890BoardEcRail(3u, "740", R8IntelExecutionMode::FaithfulElfReplay);
        assert(w10_740.wrapHazard && w10_740.wireByte == 0x80u && w10_740.decodedBackMv == 3300);
        assert(encodeW890BoardEcRail(3u, "2020", R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        assert(encodeW890BoardEcRail(3u, "0", R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        const auto w10_2030 = encodeW890BoardEcRail(3u, "2030", R8IntelExecutionMode::SafeHardwareWrite);
        assert(w10_2030.error == 0 && !w10_2030.wrapHazard && w10_2030.wireByte == 0xffu && w10_2030.decodedBackMv == 2030);

        const auto w11_520 = encodeW890BoardEcRail(4u, "520", R8IntelExecutionMode::FaithfulElfReplay);
        assert(w11_520.wrapHazard && w11_520.wireByte == 0x80u && w11_520.decodedBackMv == 1800);
        const auto w11_0 = encodeW890BoardEcRail(4u, "0", R8IntelExecutionMode::FaithfulElfReplay);
        assert(w11_0.wrapHazard && w11_0.wireByte == 0xb4u && w11_0.decodedBackMv == 1280);
        assert(encodeW890BoardEcRail(4u, "520", R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        const auto w11_530 = encodeW890BoardEcRail(4u, "530", R8IntelExecutionMode::SafeHardwareWrite);
        assert(w11_530.error == 0 && !w11_530.wrapHazard && w11_530.wireByte == 0xffu && w11_530.decodedBackMv == 530);
    }

    // 2. Three hidden clock controls (d1_5, d1_6, pushButton_7).
    {
        const auto hc = queryW890HiddenClockControls();
        assert(hc.clockReadsIssued == 0u && hc.busOpsIssued == 0u);
        for (const auto &c : hc.controls) {
            assert(!c.visible && !c.populatedByRefresh);
            markVerified(c.partialId);
        }
        MockLowLevelBus bus; MockEc ec; MockSmbus smbus;
        std::size_t ops = 999u;
        assert(executeW890HiddenClockButtonNoOp(&bus, &ec, &smbus, &ops) == 0);
        assert(ops == 0u && smbus.txLog.empty() && ec.log.empty() && bus.totalMsrWrites == 0u);
    }

    // 3. Primary Apply (pushButton, 11-rail order + probeB4 alternate addresses + EC-first refresh).
    {
        MockEc ec; MockSmbus smbus;
        W890PrimaryApplyState st;
        W890PrimaryApplyEdits ed;
        ed.lineEdit = "1800"; ed.lineEdit_2 = "1850"; ed.lineEdit_3 = "1000";
        ed.lineEdit_4 = "1900"; ed.lineEdit_5 = "1200"; ed.lineEdit_9 = "1250";
        ed.lineEdit_6 = "900"; ed.lineEdit_7 = "1100"; ed.lineEdit_8 = "1050";
        ed.lineEdit_10 = "3350"; ed.lineEdit_11 = "1850";
        const auto r = executeW890PrimaryApply(ec, smbus, st, ed, true /*probeB4 -> 0xb0/0xb4*/,
                                               R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && !r.ecGateLeaked && !ec.stopped && ec.stopCount == ec.startCount);
        assert(r.committedControls.size() == 11u);
        assert(r.committedControls[5] == "lineEdit_9" && r.committedControls[6] == "lineEdit_6");
        assert(smbus.touchedAddresses.count(0xb0u) == 1u && smbus.touchedAddresses.count(0xb4u) == 1u);
        // Verify refresh read 5 EC rails FIRST with 0x22:0x01 BEFORE 0x22:0x02!
        assert(smbus.readByteOrder.size() == 5u);
        assert(smbus.readByteOrder[0] == std::make_pair(std::uint8_t(0x22u), std::uint8_t(0x01u)));
        assert(smbus.readByteOrder[1] == std::make_pair(std::uint8_t(0x22u), std::uint8_t(0x02u)));
        assert(smbus.readByteOrder[2] == std::make_pair(std::uint8_t(0x20u), std::uint8_t(0x03u)));
        assert(smbus.readByteOrder[3] == std::make_pair(std::uint8_t(0x20u), std::uint8_t(0x02u)));
        assert(smbus.readByteOrder[4] == std::make_pair(std::uint8_t(0x20u), std::uint8_t(0x01u)));
        assert(r.refreshResult.clockReadsIssued == 0u && r.refreshResult.labelsUpdated == 19u);
        // Safe-Mode pre-validation rejects lineEdit_10=2020 BEFORE writing any of the 11 rails.
        MockEc ec2; MockSmbus smb2; W890PrimaryApplyState st2;
        W890PrimaryApplyEdits bad = ed;
        bad.lineEdit_10 = "2020";
        const auto rBad = executeW890PrimaryApply(ec2, smb2, st2, bad, false, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rBad.error == -EINVAL && smb2.writeCallCount == 0 && !rBad.dialogShown);
        markVerified("w890_mb/pushButton");
    }

    // 4. Secondary Apply (pushButton_2, exact interleaved 8-field order 12,13,14,15,20,21,22,23).
    {
        MockEc ec; MockSmbus smbus;
        W890SecondaryApplyEdits ed;
        ed.lineEdit_12 = "1"; ed.lineEdit_13 = "2"; ed.lineEdit_14 = "300"; ed.lineEdit_15 = "310";
        ed.lineEdit_20 = "3"; ed.lineEdit_21 = "4"; ed.lineEdit_22 = "320"; ed.lineEdit_23 = "330";
        const auto r = executeW890SecondaryApply(ec, smbus, ed, false, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && r.dialogShown && r.refreshResult.labelsUpdated == 19u);
        const std::vector<std::string> expectedOrder = {
            "lineEdit_12", "lineEdit_13", "lineEdit_14", "lineEdit_15",
            "lineEdit_20", "lineEdit_21", "lineEdit_22", "lineEdit_23"
        };
        assert(r.committedControls == expectedOrder);
        markVerified("w890_mb/pushButton_2");
    }

    // 5. Dis OCP (pushButton_3 -> vrm192c@0xa0 disoc/disoc2 21-step replay vs 22-step Safe-Mode).
    {
        MockEc ecRep; MockSmbus smbRep;
        const auto rep = executeW890DisOcp(ecRep, smbRep, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rep.error == 0 && !rep.dialogShown && !rep.refreshCalled && !rep.touchedNonVcoreControllers);
        assert(rep.steps.size() == 21u);
        assert(rep.page0Reg46Written && !rep.page1Reg46Written);
        assert(smbRep.touchedAddresses.size() == 1u && smbRep.touchedAddresses.count(0xa0u) == 1u);
        assert(ecRep.stopCount == 2u && ecRep.startCount == 2u && !ecRep.stopped);

        MockEc ecSafe; MockSmbus smbSafe;
        const auto safe = executeW890DisOcp(ecSafe, smbSafe, R8IntelExecutionMode::SafeHardwareWrite, true);
        assert(safe.error == 0 && safe.steps.size() == 22u && safe.page0Reg46Written && safe.page1Reg46Written);

        // Bus error mid-sequence in Safe-Mode still releases EC arbitration guard!
        MockEc ecErr; MockSmbus smbErr;
        smbErr.failWriteAtCall = 3;
        const auto rErr = executeW890DisOcp(ecErr, smbErr, R8IntelExecutionMode::SafeHardwareWrite, true);
        assert(rErr.error == -EIO && !ecErr.stopped && ecErr.stopCount == ecErr.startCount);
        markVerified("w890_mb/pushButton_3");
    }
}

// ---------------------------------------------------------------------------
// Group 4: Z790 intel_memtime::timings_adl (78 partials / 109 total rows)
// ---------------------------------------------------------------------------
void testZ790TimingsAdlAll109Rows() {
    const auto &rows = z790TimingsAdlRows();
    assert(rows.size() == 109u);
    std::size_t partialCount = 0;
    for (const auto &r : rows) {
        if (r.isR7Partial) ++partialCount;
    }
    assert(partialCount == 78u);

    // 1. Exact byte-for-byte SHA-256 parity with original Linux ELF (all-zero MMIO -> 6246 bytes)!
    {
        MockLowLevelBus bus;
        bus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x00u))] = (0x4660u << 16) | 0x8086u;
        bus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
        Z790TimingsAdlConfig cfg;
        cfg.isAdl = true; cfg.isDdr5 = true; cfg.initialScrollV = 42; cfg.initialScrollH = 17;
        const auto r0 = executeZ790TimingsAdl(bus, cfg, R8IntelExecutionMode::FaithfulElfReplay);
        assert(r0.error == 0 && r0.mchbar == 0xfed10000ULL && r0.pciDeviceMatched == 0x4660u);
        assert(r0.selectedBank == 0u && r0.probeReads == 1u && r0.totalMmioReads == 110u);
        assert(r0.restoredScrollV == 42 && r0.restoredScrollH == 0); // V-only scrollbar quirk!
        assert(r0.formattedText.size() == 6246u);
        assert(sha256Hex(r0.formattedText) == "6f8fe415f71c9954001cadb83cdb4b030d307546aade56742a6a6d8c32a8ec37");

        // Safe-Mode preserves horizontal scrollbar as well.
        const auto rSafe = executeZ790TimingsAdl(bus, cfg, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rSafe.error == 0 && rSafe.restoredScrollV == 42 && rSafe.restoredScrollH == 17);
    }

    // 2. Bank 1 fallback (16 probe reads -> 125 calls, +1 = 126 with tRCD WR 0xfedde000 fallback) + DDR4 tail.
    {
        MockLowLevelBus bus;
        bus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x00u))] = (0x4648u << 16) | 0x8086u;
        bus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
        // Fill all 16 MC0 probe bytes with 0xff or 0x19 so Bank 1 is selected!
        bus.mem[0xfed1e020ULL] = 0xff19ff19u;
        bus.mem[0xfed1e024ULL] = 0x19ff19ffu;
        bus.mem[0xfed1e820ULL] = 0xffffffffu;
        bus.mem[0xfed1e824ULL] = 0x19191919u;
        // Force tRCD WR fallback: 0xfedce000[31:24] == 0xff -> reads 0xfedde000!
        bus.mem[0xfedce000ULL] = 0xff000000u;
        bus.mem[0xfedde000ULL] = 0x26000000u; // 38
        // Distinct Bank 1 register values for tRCD (42) vs tRDPRE (14), TT_idle_counter (1), and fixed MC1 RTL
        bus.mem[0xfed2e004ULL] = (42u << 19) | (36u << 10) | 77u; // Bank 1: tRCD=42, tRAS=36, tWRPRE=77
        bus.mem[0xfed2e000ULL] = (14u << 13) | 38u;               // Bank 1: tRDPRE=14, tRP=38
        bus.mem[0xfed2e044ULL] = 0x00000301u;                     // Global_PD=1, dis_cke_tt=1, TT_idle_counter[0:0]=1
        bus.mem[0xfed2e088ULL] = (1u << 3);                       // CMD Rate = 1+1 = 2N
        bus.mem[0xfed2e020ULL] = 0x44332211u;                     // Fixed MC1 CH0 R0..R3

        Z790TimingsAdlConfig cfg;
        cfg.isAdl = true; cfg.isDdr5 = false;
        cfg.ddr4ModeReg0 = "MR0\n"; cfg.ddr4ModeReg1 = "MR1\n"; cfg.ddr4MiscTable = "MISC\n";

        const auto rep = executeZ790TimingsAdl(bus, cfg, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rep.error == 0 && rep.selectedBank == 1u && rep.bankDelta == 0x10000u);
        assert(rep.probeReads == 16u && rep.totalMmioReads == 126u && rep.trcdWrFallbackUsed);
        assert(rep.values[1] == 42u && rep.values[2] == 38u && rep.values[3] == 38u && rep.values[4] == 36u);
        assert(rep.values[5] == 2u);   // CMD Rate = 1 + 1
        assert(rep.values[10] == 42u && rep.trtpLegacyBugActive); // Row 10 legacy bug = tRCD!
        assert(rep.values[30] == 14u); // tRDPRE
        assert(rep.values[75] == 1u);  // TT_idle_counter [0:0]
        // Fixed RTL offsets (Rows 77..108) must NOT add bankDelta: Row 77 reads 0xe020[7:0]=0x19, Row 93 reads 0x1e020[7:0]=0x11!
        assert(rep.values[77] == 0x19u && rep.values[93] == 0x11u && rep.values[96] == 0x44u);
        assert(rep.formattedText.find(std::string(98u, '-') + "Misc Registers: MISC\n") != std::string::npos);

        // Safe-Mode fixes Row 10 tRTP -> 14 (0xe000[19:13]), while keeping trtpLegacyAliasValue == 42!
        const auto safe = executeZ790TimingsAdl(bus, cfg, R8IntelExecutionMode::SafeHardwareWrite);
        assert(safe.error == 0 && !safe.trtpLegacyBugActive && safe.trtpLegacyAliasValue == 42u &&
               safe.trtpCorrectedValue == 14u && safe.values[10] == 14u);
    }

    // 3. Independently verify bit-level decode of EVERY SINGLE ONE of the 109 rows (all 78 partial IDs!).
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &spec = rows[i];
        MockLowLevelBus bus;
        bus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
        const unsigned width = spec.bitHi - spec.bitLo + 1u;
        const std::uint32_t maxField = (width >= 32u) ? 0xffffffffu : ((1u << width) - 1u);
        // Pick a non-zero test pattern avoiding 0xff/0x19 on probe slot 0 (except for RTL byte 0 where 0x3a works)
        const std::uint32_t pat = (maxField == 1u) ? 1u : (std::min<std::uint32_t>(maxField, 0x3au));
        const std::uint64_t phys = spec.absoluteMmio ? 0xfedce000ULL
                                                     : (0xfed10000ULL + spec.bank0Offset);
        bus.mem[phys] = static_cast<std::uint64_t>(pat) << spec.bitLo;
        if (phys == 0xfed1e020ULL && (bus.mem[phys] & 0xffu) == 0u) {
            bus.mem[phys] |= 0x22u; // keep Bank 0 active on slot 0
        }

        Z790TimingsAdlConfig cfg;
        const auto r = executeZ790TimingsAdl(bus, cfg, R8IntelExecutionMode::FaithfulElfReplay);
        assert(r.error == 0 && r.selectedBank == 0u);
        assert(r.values[i] == static_cast<std::uint64_t>(pat) + spec.displayBias);
        if (spec.isR7Partial) {
            markVerified("intel_memtime/timings_adl/" + std::to_string(spec.rowIndex));
        }
    }

    // Verify Row 75 TT_idle_counter ignores bits [7:1] (strictly 1-bit [0:0]).
    {
        MockLowLevelBus bus;
        bus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
        bus.mem[0xfed1e044ULL] = 0x000000feu; // bits [7:1] all 1, bit 0 == 0
        Z790TimingsAdlConfig cfg;
        const auto r = executeZ790TimingsAdl(bus, cfg, R8IntelExecutionMode::FaithfulElfReplay);
        assert(r.values[75] == 0u);
    }
}

// ---------------------------------------------------------------------------
// Group 5: Z790 adl_timings (2 partials: numeric-editor, windows-report)
// ---------------------------------------------------------------------------
void testZ790AdlTimingsTwoPartials() {
    // 1. Dead 41 stored names proof vs 44 descriptors.
    assert(z790AdlTimingsDescriptors().size() == 44u);
    assert(z790AdlTimingsDeadStoredNames().size() == 41u);
    const auto proof = z790AdlTimingsDeadNamesProof();
    assert(proof.storedNameCount == 41u && proof.descriptorCount == 44u &&
           proof.elfReadReferences == 0u && proof.namesVectorIsWriteOnlyDead);
    assert(proof.omittedOrdinals[0] == 33u && proof.omittedOrdinals[1] == 34u && proof.omittedOrdinals[2] == 35u);

    // 2. Numeric editor: empty guard, out-of-range >= 44, CMD Rate ebx vs r14 bug, SAGV 1..N-1,0 + broadcast.
    {
        MockLowLevelBus bus;
        Z790AdlTimingsEditRequest emptyReq;
        emptyReq.ordinalText = ""; emptyReq.valueText = "16";
        const auto rEmpty = executeZ790AdlTimingsEdit(bus, emptyReq, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rEmpty.error == -EINVAL && rEmpty.dialogTitle == "Error" && rEmpty.dialogBody == "Nothing to Write!");
        assert(bus.ocmb150Writes == 0u);

        Z790AdlTimingsEditRequest oobReq;
        oobReq.ordinalText = "44"; oobReq.valueText = "10";
        const auto rOob = executeZ790AdlTimingsEdit(bus, oobReq, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rOob.error == -ERANGE && rOob.outOfRangeTriggered);

        // CMD Rate (ordinal 4): FaithfulElfReplay skips -1 and does NOT poll after 0x8000001f writes!
        MockLowLevelBus busRep;
        Z790AdlTimingsEditRequest cmdReq;
        cmdReq.ordinalText = "4"; cmdReq.valueText = "2"; cmdReq.channelSlot = 1u; cmdReq.sagvCount = 3u;
        const auto rCmdRep = executeZ790AdlTimingsEdit(busRep, cmdReq, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rCmdRep.error == 0 && rCmdRep.cmdRateBugReproduced && !rCmdRep.cmdRateBugFixed);
        assert(rCmdRep.writtenFieldValue == 2u); // raw un-decremented!
        assert(rCmdRep.broadcastTargetZeroIssued);
        // SAGV order: sagv=1 (tgt=3), sagv=2 (tgt=3), sagv=0 (tgt=3), broadcast (tgt=0, sagv=0) = 4 ops!
        assert(rCmdRep.ocmbWrites.size() == 4u);
        assert(rCmdRep.ocmbWrites[0].sagv == 1u && rCmdRep.ocmbWrites[0].target == 3u);
        assert(rCmdRep.ocmbWrites[1].sagv == 2u && rCmdRep.ocmbWrites[1].target == 3u);
        assert(rCmdRep.ocmbWrites[2].sagv == 0u && rCmdRep.ocmbWrites[2].target == 3u);
        assert(rCmdRep.ocmbWrites[3].sagv == 0u && rCmdRep.ocmbWrites[3].target == 0u);
        // Raw ELF polls ONLY after 0x8000001e reads (4 reads), NEVER after 0x8000001f writes!
        assert(busRep.ocmb150Reads == 4u);

        // SafeHardwareWrite fixes CMD Rate -> writes val - 1 == 1, polls after BOTH reads and writes (8 reads)!
        MockLowLevelBus busSafe;
        const auto rCmdSafe = executeZ790AdlTimingsEdit(busSafe, cmdReq, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rCmdSafe.error == 0 && rCmdSafe.cmdRateBugFixed && !rCmdSafe.cmdRateBugReproduced);
        assert(rCmdSafe.writtenFieldValue == 1u && busSafe.ocmb150Reads == 8u);

        // SafeHardwareWrite rejects CMD Rate == 0 or 4!
        Z790AdlTimingsEditRequest cmdBad = cmdReq; cmdBad.valueText = "0";
        assert(executeZ790AdlTimingsEdit(busSafe, cmdBad, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        cmdBad.valueText = "4";
        assert(executeZ790AdlTimingsEdit(busSafe, cmdBad, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);

        // RTL ordinal 36 (idx=13) has NO target=0 broadcast write!
        MockLowLevelBus busRtl;
        Z790AdlTimingsEditRequest rtlReq;
        rtlReq.ordinalText = "36"; rtlReq.valueText = "65"; rtlReq.channelSlot = 0u; rtlReq.sagvCount = 2u;
        const auto rRtl = executeZ790AdlTimingsEdit(busRtl, rtlReq, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rRtl.error == 0 && !rRtl.broadcastTargetZeroIssued && rRtl.ocmbWrites.size() == 2u);
        assert(rRtl.ocmbWrites[0].sagv == 1u && rRtl.ocmbWrites[1].sagv == 0u);

        // Ordinal 33 (tRPab_ext, omitted from dead names[41]) STILL aligns 1:1 with descriptor 33!
        Z790AdlTimingsEditRequest ord33;
        ord33.ordinalText = "33"; ord33.valueText = "12"; ord33.sagvCount = 1u;
        const auto r33 = executeZ790AdlTimingsEdit(busRtl, ord33, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r33.error == 0 && r33.broadcastTargetZeroIssued && r33.ocmbWrites[0].ocmbIndex == 6u);

        // OCMB busy timeout returns -ETIMEDOUT cleanly (no infinite spin!).
        MockLowLevelBus busHang;
        busHang.ocmbStuckBusy = true;
        Z790AdlTimingsEditRequest hangReq;
        hangReq.ordinalText = "0"; hangReq.valueText = "32"; hangReq.maxOcmbPolls = 5u;
        const auto rHang = executeZ790AdlTimingsEdit(busHang, hangReq, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rHang.error == -ETIMEDOUT);

        // timings_adl3 formatter & mem_profile.sav round-trip.
        int err = 0;
        const std::string repTxt = formatZ790AdlTimingsReport(busSafe, 1u, 100u, &err);
        assert(err == 0 && repTxt.find("33 :  tRPab_ext") != std::string::npos);
        assert(repTxt.find("36 :  Round Trip Latency MC0 CH0 R0") != std::string::npos);

        const std::array<bool, 4> present{{true, false, true, false}};
        const std::string sav = saveZ790AdlMemProfileCsv(busSafe, present, 100u, &err);
        assert(err == 0 && sav.find("1,0,1,0,") == 0u);
        std::size_t loadedWrites = 0;
        assert(loadZ790AdlMemProfileCsv(busSafe, sav, 1u, R8IntelExecutionMode::SafeHardwareWrite, 100u, &loadedWrites) == 0);
        assert(loadedWrites == 2u * (36u * 2u + 8u * 1u));
        markVerified("adl_timings/numeric-editor");
    }

    // 3. Explicit Windows PE archived-evidence boundary.
    {
        const auto b = z790AdlTimingsWindowsBoundary();
        assert(b.edition == "linux-elf-verified");
        assert(!b.windowsPeFormatterVerified && !b.toolExePresent);
        assert(b.archivedPeRefreshRva == 0x50cf70ULL && b.archivedPePublishSiteRva == 0x50d2e8ULL);
        markVerified("adl_timings/windows-report");
    }
}

// ---------------------------------------------------------------------------
// Group 6: Z790 intel_ctl (14 buttons + 29 domain_2 cases incl. 11 partials)
// ---------------------------------------------------------------------------
void testZ790IntelCtlButtonsAndDomain2() {
    assert(z790IntelCtlVoltageDomains(false).size() == 6u);
    assert(z790IntelCtlVoltageDomains(true).size() == 10u);
    const auto &d2Names = z790IntelCtlDomain2Names();
    assert(d2Names.size() == 29u);
    assert(std::string(d2Names[21]) == "IVR Faults Dis");
    assert(std::string(d2Names[22]) == "IVR Eff Dis");
    assert(std::string(d2Names[28]) == "HW_Guide_Sch");
    for (unsigned i = 0; i < 29u; ++i) {
        assert(z790IntelCtlDomain2ShowsAuxCoreEdit(i) == (i == 5u));
    }

    // --- All 14 Buttons ---
    // PushButton1: Apply Voltage (Adaptive / Manual / Offset with 0.9766129 divisor)
    {
        MockLowLevelBus bus; Z790IntelCtlPlatformState plat; Z790IntelCtlButtonInputs in;
        in.voltageDomainIndex = 0u; in.voltageMode = Z790VoltageMode::Manual; in.voltageText = "1250";
        const auto r = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                 Z790IntelCtlButton::PushButton1, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && r.dialogShown && !r.refreshCalled);
        const std::uint32_t expectedCode = static_cast<std::uint32_t>(static_cast<std::int32_t>(1250.0 / 0.9766129));
        assert(((bus.ocmbRegs[0x10u] >> 8) & 0xfffu) == expectedCode);
        assert(((bus.ocmbRegs[0x10u] >> 20) & 1u) == 1u);

        // Offset negative mode
        in.voltageMode = Z790VoltageMode::Offset; in.voltageText = "-50";
        const auto rOff = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                    Z790IntelCtlButton::PushButton1, in, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rOff.error == 0 && (bus.ocmbRegs[0x10u] & 0x80000000u) != 0u);

        // Safe-Mode bit-width range guards: reject negative/overflow Adaptive/Manual and overflow Offset with 0 OCMB writes.
        {
            MockLowLevelBus bGuard;
            Z790IntelCtlButtonInputs badV;
            badV.voltageDomainIndex = 0u; badV.voltageMode = Z790VoltageMode::Manual; badV.voltageText = "4001";
            assert(executeZ790IntelCtlButton(bGuard, nullptr, nullptr, plat, Z790IntelCtlButton::PushButton1, badV, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            badV.voltageText = "-1";
            assert(executeZ790IntelCtlButton(bGuard, nullptr, nullptr, plat, Z790IntelCtlButton::PushButton1, badV, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            badV.voltageMode = Z790VoltageMode::Offset; badV.voltageText = "1000";
            assert(executeZ790IntelCtlButton(bGuard, nullptr, nullptr, plat, Z790IntelCtlButton::PushButton1, badV, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            badV.voltageText = "-1001";
            assert(executeZ790IntelCtlButton(bGuard, nullptr, nullptr, plat, Z790IntelCtlButton::PushButton1, badV, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            assert(bGuard.ocmb150Writes == 0u);
        }
        markVerified("intel_ctl/pushButton");
    }

    // PushButton2: Apply Ratios
    {
        MockLowLevelBus bus; Z790IntelCtlPlatformState plat; Z790IntelCtlButtonInputs in;
        in.pRatios = {{"58", "58", "56", "56", "55", "55", "54", "54"}};
        in.pCounts = {{"1", "2", "3", "4", "5", "6", "7", "8"}};
        in.eRatios = {{"43", "43", "42", "42", "41", "41", "40", "40"}};
        in.eCounts = {{"1", "2", "3", "4", "5", "6", "7", "8"}};
        const auto r = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                 Z790IntelCtlButton::PushButton2, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && r.dialogShown && r.refreshCalled);
        assert((bus.msrAt(0u, 0x1adu) & 0xffu) == 58u && (bus.msrAt(0u, 0x650u) & 0xffu) == 43u);
        // Safe-Mode pre-validation rejects non-numeric or >255 ratios with 0 MSR writes.
        {
            MockLowLevelBus bBad;
            Z790IntelCtlButtonInputs badIn = in;
            badIn.pRatios[0] = "bad";
            assert(executeZ790IntelCtlButton(bBad, nullptr, nullptr, plat, Z790IntelCtlButton::PushButton2, badIn, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            badIn = in; badIn.eRatios[3] = "300";
            assert(executeZ790IntelCtlButton(bBad, nullptr, nullptr, plat, Z790IntelCtlButton::PushButton2, badIn, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            assert(bBad.totalMsrWrites == 0u);
        }
        markVerified("intel_ctl/pushButton_2");
    }

    // PushButton3: Maxout All Limits (exact 13 steps)
    {
        MockLowLevelBus bus; Z790IntelCtlPlatformState plat; Z790IntelCtlButtonInputs in;
        bus.msr[{0u, 0x1adu}] = 55u;
        const auto r = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                 Z790IntelCtlButton::PushButton3, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && r.dialogShown && r.refreshCalled && r.opsLog.size() == 13u);
        assert(bus.msrAt(0u, 0x610u) == UINT64_C(0x00fe7fff00fe7fff));
        assert((bus.msrAt(0u, 0x601u) & 0x3fffu) == 0x1fffu);
        assert((bus.ocmbRegs[0x16u] & 0x800003ffu) == 0x800003ffu);
        assert((bus.ocmbRegs[0x18u] & 0x1eu) == 0x1eu); // bits 1,2,3,4 set!
        markVerified("intel_ctl/pushButton_3");
    }

    // PushButton4: Write (29-way domain_2) -- test EVERY SINGLE ONE of the 29 cases (incl. all 11 partials!)
    {
        MockLowLevelBus bus; Z790IntelCtlPlatformState plat;
        bus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
        Z790IntelCtlButtonInputs emptyIn;
        emptyIn.domain2Req.domain2Index = 0u; emptyIn.domain2Req.valueText = "";
        const auto rEmpty = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                      Z790IntelCtlButton::PushButton4, emptyIn, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rEmpty.error == -EINVAL && rEmpty.dialogTitle == "Error" && rEmpty.dialogBody == "Nothing to Write!");

        // Loop all 29 cases 0..28
        for (unsigned idx = 0; idx < 29u; ++idx) {
            Z790IntelCtlButtonInputs in;
            in.domain2Req.domain2Index = idx;
            in.domain2Req.valueText = (idx == 2u) ? "85" : (idx == 16u || idx == 17u ? "1" : "42");
            const auto r = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                     Z790IntelCtlButton::PushButton4, in, R8IntelExecutionMode::FaithfulElfReplay);
            assert(r.error == 0 && !r.refreshCalled);
            if (idx == 5u) assert(!r.dialogShown); // case 5 skips "Applied!"
            else assert(r.dialogShown && r.dialogBody == "Applied!");
        }

        // Verify TAU (case 2) bug in FaithfulElfReplay (edx[23:17]) vs fixed in SafeHardwareWrite (eax[23:17])!
        {
            MockLowLevelBus bTau;
            bTau.msr[{0u, 0x610u}] = 0u;
            Z790IntelCtlDomain2Request rq; rq.domain2Index = 2u; rq.valueText = "65";
            const auto rRep = executeZ790IntelCtlDomain2(bTau, plat, rq, R8IntelExecutionMode::FaithfulElfReplay);
            assert(rRep.error == 0 && rRep.tauPl2WindowBugReproduced && !rRep.tauPl1WindowFixed);
            assert(((bTau.msrAt(0u, 0x610u) >> 49) & 0x7fu) == 65u);
            assert(((bTau.msrAt(0u, 0x610u) >> 17) & 0x7fu) == 0u);

            bTau.msr[{0u, 0x610u}] = 0u;
            const auto rSafe = executeZ790IntelCtlDomain2(bTau, plat, rq, R8IntelExecutionMode::SafeHardwareWrite);
            assert(rSafe.error == 0 && rSafe.tauPl1WindowFixed && !rSafe.tauPl2WindowBugReproduced);
            assert(((bTau.msrAt(0u, 0x610u) >> 17) & 0x7fu) == 65u);
            assert(((bTau.msrAt(0u, 0x610u) >> 49) & 0x7fu) == 0u);
        }

        // Verify Disable TVB Clipping (case 16) inverted polarity: val=1 SETS bit 2, val=0 CLEARS bit 2!
        {
            MockLowLevelBus bTvb;
            Z790IntelCtlDomain2Request rq; rq.domain2Index = 16u; rq.valueText = "1";
            const auto r1 = executeZ790IntelCtlDomain2(bTvb, plat, rq, R8IntelExecutionMode::SafeHardwareWrite);
            assert(r1.error == 0 && r1.tvbClippingInvertedPolarity && (bTvb.ocmbRegs[0x18u] & 0x04u) == 0x04u);
            rq.valueText = "0";
            const auto r0 = executeZ790IntelCtlDomain2(bTvb, plat, rq, R8IntelExecutionMode::SafeHardwareWrite);
            assert(r0.error == 0 && (bTvb.ocmbRegs[0x18u] & 0x04u) == 0u);
        }

        // Verify Disable TVB V Opt (case 17): Dual-SET AND Dual-CLEAR (toggles BOTH bit 3 and bit 4)!
        {
            MockLowLevelBus bOpt;
            Z790IntelCtlDomain2Request rq; rq.domain2Index = 17u; rq.valueText = "1";
            const auto r1 = executeZ790IntelCtlDomain2(bOpt, plat, rq, R8IntelExecutionMode::FaithfulElfReplay);
            assert(r1.error == 0 && r1.tvbVOptDualToggleTriggered && (bOpt.ocmbRegs[0x18u] & 0x18u) == 0x18u);
            rq.valueText = "0";
            const auto r0 = executeZ790IntelCtlDomain2(bOpt, plat, rq, R8IntelExecutionMode::FaithfulElfReplay);
            assert(r0.error == 0 && r0.tvbVOptDualToggleTriggered && (bOpt.ocmbRegs[0x18u] & 0x18u) == 0u);
        }

        // Verify Case 5 Safe-Mode rejects val > 255, non-numeric auxCoreEditText, and OOB core >= physCores with 0 OCMB writes.
        {
            MockLowLevelBus bCase5;
            Z790IntelCtlDomain2Request rq; rq.domain2Index = 5u; rq.valueText = "300";
            assert(executeZ790IntelCtlDomain2(bCase5, plat, rq, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            rq.valueText = "55"; rq.auxCoreEditText = "bad";
            assert(executeZ790IntelCtlDomain2(bCase5, plat, rq, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            rq.auxCoreEditText = "99";
            assert(executeZ790IntelCtlDomain2(bCase5, plat, rq, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            assert(bCase5.ocmb150Writes == 0u);
            rq.auxCoreEditText = "2";
            const auto ok5 = executeZ790IntelCtlDomain2(bCase5, plat, rq, R8IntelExecutionMode::SafeHardwareWrite);
            assert(ok5.error == 0 && !ok5.dialogShown && bCase5.ocmb150Writes > 0u);
        }

        // Verify FIVR Spread (19), FIVR FSW (20), MSR 0x1fc (23..27), MSR 0x17d1 (28).
        assert((bus.mem[0xfed15a08ULL] & 0x1ffu) == (0x100u | 42u));
        assert(bus.mem[0xfed15a18ULL] != 0u);
        assert((bus.msrAt(0u, 0x1fcu) & UINT64_C(0x031c0000)) == UINT64_C(0x031c0000));
        assert((bus.msrAt(0u, 0x17d1u) & 1u) == 1u);

        markVerified("intel_ctl/pushButton_4");
        static const unsigned kPartialDom2[11] = {0u, 1u, 2u, 3u, 4u, 11u, 12u, 13u, 14u, 15u, 16u};
        for (unsigned id : kPartialDom2) {
            markVerified("intel_ctl/domain_2/" + std::to_string(id));
        }
    }

    // PushButton5: Apply Core
    {
        MockLowLevelBus bus; Z790IntelCtlPlatformState plat; Z790IntelCtlButtonInputs in;
        in.pCoreTargetText = "57"; in.eCoreTargetText = "44";
        const auto r = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                 Z790IntelCtlButton::PushButton5, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && r.dialogShown && r.refreshCalled);
        assert((bus.msrAt(0u, 0x1adu) & 0xffu) == 57u && (bus.msrAt(0u, 0x650u) & 0xffu) == 44u);
        // Safe-Mode pre-validation rejects bad/overflow P/E-core target before any MSR/OCMB write.
        {
            MockLowLevelBus bBad;
            Z790IntelCtlButtonInputs badIn; badIn.pCoreTargetText = "bad"; badIn.eCoreTargetText = "44";
            assert(executeZ790IntelCtlButton(bBad, nullptr, nullptr, plat, Z790IntelCtlButton::PushButton5, badIn, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            badIn.pCoreTargetText = "57"; badIn.eCoreTargetText = "300";
            assert(executeZ790IntelCtlButton(bBad, nullptr, nullptr, plat, Z790IntelCtlButton::PushButton5, badIn, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
            assert(bBad.totalMsrWrites == 0u);
        }
        markVerified("intel_ctl/pushButton_5");
    }

    // PushButton6: Apply Ring (MAXIMUS + RKL temporary VCore safety bump & restore)
    {
        MockLowLevelBus bus; MockEc ec;
        ec.ecRam[{static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0xe7u)}] = 1u; // manual mode active
        Z790IntelCtlPlatformState plat;
        plat.isMaximus = true; plat.isRkl = true; plat.currentVcoreMv = 1400u;
        Z790IntelCtlButtonInputs in; in.ringTargetText = "50";
        const auto r = executeZ790IntelCtlButton(bus, &ec, nullptr, plat,
                                                 Z790IntelCtlButton::PushButton6, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && r.dialogShown && !r.refreshCalled);
        assert(r.ringVcoreBumped && r.ringBumpTargetMv == 1750u && r.ringVcoreRestored && plat.currentVcoreMv == 1400u);
        assert((bus.msrAt(0u, 0x620u) & 0xffffu) == ((50u << 8) | 50u));
        markVerified("intel_ctl/pushButton_6");
    }

    // PushButton7: Apply BCLK (Branch A internal 0x22/0x23 vs Branch B external 0xd2 ramp + MAXIMUS fd1)
    {
        // Branch A: OCMB 0x80000005 returns 0 -> internal OCMB 0x22/0x23 (even on MAXIMUS with empty pcieText!)
        MockLowLevelBus busA; Z790IntelCtlPlatformState platA; platA.isMaximus = true;
        Z790IntelCtlButtonInputs inA;
        inA.bclkText = "102.5"; inA.pcieText = "";
        const auto rA = executeZ790IntelCtlButton(busA, nullptr, nullptr, platA,
                                                  Z790IntelCtlButton::PushButton7, inA, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rA.error == 0 && rA.bclkUsedInternalOcmb && !rA.bclkUsedExternalCg0xd2 && !rA.dialogShown && rA.refreshCalled);
        assert((busA.ocmbRegs[0x22u] & 0x1fffffu) == 102500u);

        // Branch B: OCMB 0x80000005 returns non-zero -> external 0xd2 ramp in 0.1 MHz / 10 ms steps
        MockLowLevelBus busB; MockEc ecB; MockSmbus smbB;
        busB.ocmbRegs[0x05u] = 100000u;
        Z790IntelCtlPlatformState platB;
        platB.isMaximus = true; platB.currentFd0Mhz = 100.0; platB.currentFd1Mhz = 100.0;
        Z790IntelCtlButtonInputs inB; inB.bclkText = "100.3"; inB.pcieText = "100.2";
        const auto rB = executeZ790IntelCtlButton(busB, &ecB, &smbB, platB,
                                                  Z790IntelCtlButton::PushButton7, inB, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rB.error == 0 && rB.bclkUsedExternalCg0xd2 && rB.bclkFd0RampSteps == 3u && rB.bclkFd1RampSteps == 2u);
        assert(ecB.i2cWriteCount == 5u && !rB.dialogShown && rB.refreshCalled);

        // Safe-Mode rejects non-numeric/zero BCLK and (on MAXIMUS Branch B) empty/bad pcieText with 0 clockgen writes!
        MockEc ecB2; MockSmbus smbB2;
        Z790IntelCtlButtonInputs inBadPcie; inBadPcie.bclkText = "100.3"; inBadPcie.pcieText = "";
        assert(executeZ790IntelCtlButton(busB, &ecB2, &smbB2, platB,
                                         Z790IntelCtlButton::PushButton7, inBadPcie, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        assert(ecB2.i2cWriteCount == 0u && smbB2.writeCallCount == 0);
        inB.bclkText = "0";
        assert(executeZ790IntelCtlButton(busB, &ecB2, &smbB2, platB,
                                         Z790IntelCtlButton::PushButton7, inB, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        inB.bclkText = "bad-bclk";
        assert(executeZ790IntelCtlButton(busB, &ecB2, &smbB2, platB,
                                         Z790IntelCtlButton::PushButton7, inB, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        assert(ecB2.i2cWriteCount == 0u && smbB2.writeCallCount == 0);
        markVerified("intel_ctl/pushButton_7");
    }

    // PushButton8: Per-Core Matrix (7-arg vs 6-arg, desktop double-write, NVL/GNR-SP retry)
    {
        MockLowLevelBus bus; Z790IntelCtlPlatformState plat; plat.physCores = 8; plat.pCores = 4; plat.eCores = 4;
        Z790IntelCtlButtonInputs in;
        for (unsigned i = 0; i < 8u; ++i) {
            Z790PerCoreRowInput row;
            row.ratioText = (i < 4u) ? "56" : "43";
            row.voltageMvText = "1300";
            row.offsetMvText = "-25";
            row.overrideChecked = (i % 2u == 0u);
            in.perCoreRows.push_back(row);
        }
        const auto r = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                 Z790IntelCtlButton::PushButton8, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && r.dialogShown && r.refreshCalled);
        assert((bus.ocmbRegs[0x14u] & 0x08u) == 0x08u); // percoreoverride_en()

        // NVL/GNR-SP retry on status 0x04
        MockLowLevelBus busNvl; busNvl.ocmbNvlRetryRemaining = 2u;
        Z790IntelCtlPlatformState platNvl = plat; platNvl.isArlOrNvl = true;
        const auto rNvl = executeZ790IntelCtlButton(busNvl, nullptr, nullptr, platNvl,
                                                    Z790IntelCtlButton::PushButton8, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rNvl.error == 0 && busNvl.ocmbNvlRetryRemaining == 0u);
        // Safe-Mode rejects invalid non-numeric signed offset before any OCMB write.
        MockLowLevelBus busBadOff;
        Z790IntelCtlButtonInputs badOffIn = in;
        badOffIn.perCoreRows[0].offsetMvText = "bad-offset";
        const auto rBadOff = executeZ790IntelCtlButton(busBadOff, nullptr, nullptr, plat,
                                                       Z790IntelCtlButton::PushButton8, badOffIn, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rBadOff.error == -EINVAL && busBadOff.totalMsrWrites == 0u);
        markVerified("intel_ctl/pushButton_8");
    }

    // PushButton9: XOC
    {
        MockLowLevelBus bus; Z790IntelCtlPlatformState plat; Z790IntelCtlButtonInputs in;
        const auto r = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                 Z790IntelCtlButton::PushButton9, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && r.spawnedWindow == "adl_xoc" && r.quitOnCloseFlag && r.deleteOnCloseFlag);
        assert(bus.totalMsrWrites == 0u && !r.dialogShown && !r.refreshCalled);
        markVerified("intel_ctl/pushButton_9");
    }

    // PushButton10: Toggle Dynamic Mem (alternates 1 and 4 at MCHBAR + 0x5da0/0x5da4)
    {
        MockLowLevelBus bus;
        bus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
        Z790IntelCtlPlatformState plat; Z790IntelCtlButtonInputs in;
        const auto r1 = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                  Z790IntelCtlButton::PushButton10, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r1.error == 0 && r1.dynMemWrittenVal == 1u && plat.dynMemToggle == true);
        assert(bus.mem[0xfed15da0ULL] == 1u && bus.mem[0xfed15da4ULL] == 0x80000122u);
        const auto r2 = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                  Z790IntelCtlButton::PushButton10, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r2.error == 0 && r2.dynMemWrittenVal == 4u && plat.dynMemToggle == false);
        assert(bus.mem[0xfed15da0ULL] == 4u && !r2.dialogShown && !r2.refreshCalled);
        markVerified("intel_ctl/pushButton_10");
    }

    // PushButton11 & PushButton12: 16-row profile.pro Save/Load + row12[1]<<16 bug + rows>9 vs .at(15) bug + Wr1AE unconditional!
    {
        MockLowLevelBus bus; Z790IntelCtlPlatformState plat; plat.physCores = 4; plat.pCores = 4; plat.eCores = 0; plat.isAdl = false;
        Z790IntelCtlButtonInputs saveIn;
        saveIn.profileToSave.pCoreRatios = {{55, 55, 54, 54, 53, 53, 52, 52}};
        saveIn.profileToSave.pCoreCounts = {{1, 2, 3, 4, 5, 6, 7, 8}};
        saveIn.profileToSave.eCoreRatios = {{40, 40, 40, 40, 40, 40, 40, 40}};
        saveIn.profileToSave.eCoreCounts = {{1, 2, 3, 4, 5, 6, 7, 8}};
        saveIn.profileToSave.bclkMhz = 100.0;
        saveIn.profileToSave.pcieMhz = 100.0;
        saveIn.profileToSave.perCoreRatios = {55, 55, 54, 54};
        saveIn.profileToSave.perCoreVoltagesMv = {1300, 1300, 1300, 1300};
        saveIn.profileToSave.perCoreOverrides = {1, 1, 0, 0};
        saveIn.profileToSave.perCoreOffsetsMv = {0, 0, 0, 0};
        saveIn.profileToSave.syncLockFlag = 1.0;
        saveIn.profileToSave.cacheRatio620 = {{50, 45}};
        saveIn.profileToSave.ringOcmb210 = {{0x0032, 0x0001}};
        saveIn.profileToSave.tvbOcmb018 = {{0x0006, 0x0005}}; // hi16=0x0005 tests missing << 16 bug!
        saveIn.profileToSave.coreVfOffsetsMv = {10, -20};
        saveIn.profileToSave.ringVfOffsetsMv = {15};
        saveIn.profileToSave.octvbTuples.push_back({{0, 1, 130 /*clamped<=115*/, 2, 3}});

        // Open failure dialog check
        saveIn.simulateSaveOpenFailure = true;
        const auto rFail = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                     Z790IntelCtlButton::PushButton11, saveIn, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rFail.error == -EIO && rFail.dialogTitle == ".." && rFail.dialogBody == "File not saved");

        // Normal Save
        saveIn.simulateSaveOpenFailure = false;
        const auto rSave = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                     Z790IntelCtlButton::PushButton11, saveIn, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rSave.error == 0 && !rSave.savedProfileCsv.empty());
        markVerified("intel_ctl/pushButton_11");

        // Load in FaithfulElfReplay: reproduces row12 missing << 16 (0x0006 | 0x0005 == 0x0007!) AND unconditional Wr1AE!
        Z790IntelCtlButtonInputs loadIn;
        loadIn.profileCsvToLoad = rSave.savedProfileCsv;
        const auto rLoadRep = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                        Z790IntelCtlButton::PushButton12, loadIn, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rLoadRep.error == 0 && rLoadRep.dialogTitle == "Profile" && rLoadRep.dialogBody == "Applied!");
        assert(rLoadRep.loadProfileResult.row12ShiftBugReproduced && rLoadRep.loadProfileResult.row12WrittenEax == 0x00000007u);
        assert(rLoadRep.loadProfileResult.octvbApplyPasses == 3u);
        assert(bus.hasMsr(0u, 0x1aeu)); // Unconditional Wr1AE even though !isAdl && physCores == 4!

        // Load in SafeHardwareWrite: fixes row12 << 16 (0x00050006)!
        const auto rLoadSafe = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                         Z790IntelCtlButton::PushButton12, loadIn, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rLoadSafe.error == 0 && rLoadSafe.loadProfileResult.row12ShiftBugFixed &&
               rLoadSafe.loadProfileResult.row12WrittenEax == 0x00050006u);

        // Truncated 12-row CSV: FaithfulElfReplay passes rows>9 and hits -ERANGE at row 12; SafeHardwareWrite rejects w/ 0 writes!
        std::string truncCsv;
        std::istringstream iss(rSave.savedProfileCsv);
        std::string line;
        for (int i = 0; i < 12 && std::getline(iss, line); ++i) truncCsv += line + "\n";

        MockLowLevelBus busTruncRep, busTruncSafe;
        loadIn.profileCsvToLoad = truncCsv;
        const auto rTruncRep = executeZ790IntelCtlButton(busTruncRep, nullptr, nullptr, plat,
                                                         Z790IntelCtlButton::PushButton12, loadIn, R8IntelExecutionMode::FaithfulElfReplay);
        assert(rTruncRep.error == -ERANGE && rTruncRep.loadProfileResult.outOfRangeTriggered &&
               rTruncRep.loadProfileResult.outOfRangeRow == 12u);

        const auto rTruncSafe = executeZ790IntelCtlButton(busTruncSafe, nullptr, nullptr, plat,
                                                          Z790IntelCtlButton::PushButton12, loadIn, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rTruncSafe.error == -EINVAL && busTruncSafe.totalMsrWrites == 0u);
        markVerified("intel_ctl/pushButton_12");
    }

    // PushButton13: Synch All Overrides (pure UI, 0 HW writes)
    {
        MockLowLevelBus bus; Z790IntelCtlPlatformState plat; plat.physCores = 6;
        plat.overrideChecked.fill(false);
        Z790IntelCtlButtonInputs in;
        const auto r = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                 Z790IntelCtlButton::PushButton13, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && bus.totalMsrWrites == 0u && !r.dialogShown && !r.refreshCalled);
        for (unsigned i = 0; i < 6u; ++i) assert(plat.overrideChecked[i]);
        assert(!plat.overrideChecked[6]);
        markVerified("intel_ctl/pushButton_13");
    }

    // PushButton14: Loop Boost Curve (sweeps threads, respects close/stop flag cleanly)
    {
        MockLowLevelBus bus; Z790IntelCtlPlatformState plat; plat.logicalCores = 6; plat.boostLoopRunning = true;
        Z790IntelCtlButtonInputs in; in.stopLoopAfterThreads = 3u;
        const auto r = executeZ790IntelCtlButton(bus, nullptr, nullptr, plat,
                                                 Z790IntelCtlButton::PushButton14, in, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0 && !plat.boostLoopRunning && r.boostLoopLabels.size() == 3u);
        assert(r.boostLoopLabels[0] == "1 threads" && r.boostLoopLabels[2] == "3 threads");
        assert(r.boostLoopPrimerCounts[0] == UINT64_C(50000000000));
        assert(r.boostLoopPrimerCounts[1] == UINT64_C(25000000000));
        markVerified("intel_ctl/pushButton_14");
    }
}

// ---------------------------------------------------------------------------
// Group 7: R10 Wave 2 Regressions (R10-D0708-19, F-02 UBSan, SA-05 POD init)
// ---------------------------------------------------------------------------
void testR10Wave2GapsFixes() {
    // 1. SA-05: Default-constructed W890HiddenClockControl & W890HiddenClockState have deterministic zero init!
    {
        W890HiddenClockControl ctrl;
        assert(ctrl.partialId == nullptr && ctrl.control == nullptr && ctrl.kind == nullptr);
        assert(!ctrl.visible && !ctrl.populatedByRefresh && ctrl.slotBehavior == nullptr);

        W890HiddenClockState st;
        assert(st.clockReadsIssued == 0u && st.busOpsIssued == 0u);
        for (std::size_t i = 0; i < st.controls.size(); ++i) {
            assert(st.controls[i].partialId == nullptr && !st.controls[i].visible);
        }
    }

    // 2. R10-D0708-19: wrRatioMaskedCore (Z790 domain_2 case 6) uses OCMB 0x8000001c/0x8000001d (NOT 0x10/0x11) + Q11 poll!
    {
        MockLowLevelBus bus;
        Z790IntelCtlPlatformState plat;
        plat.physCores = 2;
        bus.ocmbRegs[0x1cu] = 0x00003830u; // live 0x1c value
        bus.ocmbRegs[0x10u] = 0xdeadbeefu; // 0x10 MUST NOT be touched!
        Z790IntelCtlDomain2Request rq;
        rq.domain2Index = 6u; // OCMB Max Per Core Ratio
        rq.valueText = "54";
        const auto r = executeZ790IntelCtlDomain2(bus, plat, rq, R8IntelExecutionMode::SafeHardwareWrite);
        assert(r.error == 0);
        assert(bus.ocmbRegs[0x10u] == 0xdeadbeefu); // 0x10/11 untouched!
        assert(bus.ocmbRegs[0x1cu] == 0x00003836u); // 0x1d wrote byte0=54(0x36), preserved [31:8]=0x38!
        // 2 cores x (GET 0x1c + SET 0x1d) = 4 polled transactions -> 4 reads
        assert(bus.ocmb150Reads == 4u);
    }

    // 3. F-02 UBSan float-cast-overflow guards on loadZ790AdlMemProfileCsv & executeZ790IntelCtlLoadProfile
    {
        MockLowLevelBus bus;
        std::size_t writes = 0u;
        // Negative value in ADL mem profile CSV -> rejected with -EINVAL, 0 writes
        std::string badMemCsv = "1,0,0,0\n-5";
        for (std::size_t i = 1u; i < z790AdlTimingsDescriptors().size(); ++i) badMemCsv += ",1";
        badMemCsv += "\n";
        assert(loadZ790AdlMemProfileCsv(bus, badMemCsv, 1u, R8IntelExecutionMode::SafeHardwareWrite, 50u, &writes) == -EINVAL);
        assert(writes == 0u);

        // Huge finite value (1e20) -> rejected with -EINVAL, 0 writes
        std::string hugeMemCsv = "1,0,0,0\n1e20";
        for (std::size_t i = 1u; i < z790AdlTimingsDescriptors().size(); ++i) hugeMemCsv += ",1";
        hugeMemCsv += "\n";
        assert(loadZ790AdlMemProfileCsv(bus, hugeMemCsv, 1u, R8IntelExecutionMode::SafeHardwareWrite, 50u, &writes) == -EINVAL);
        assert(writes == 0u);

        // executeZ790IntelCtlLoadProfile: out-of-range / negative / 1e20 / extreme BCLK in Replay & Safe -> -EINVAL (0 UB!)
        Z790IntelCtlPlatformState plat;
        plat.physCores = 2;
        plat.isAdl = true;
        // Negative ratio in Row 0
        std::string badRow0 = "-1,55,54,54,53,53,52,52\n1,2,3,4,5,6,7,8\n40,40,40,40,40,40,40,40\n1,2,3,4,5,6,7,8\n"
                              "100,100\n55,54\n1200,1200\n0,0\n0,0\n0\n42,24\n100,0\n0,0\n0\n0\n0,0,50,0,0\n";
        assert(executeZ790IntelCtlLoadProfile(bus, nullptr, nullptr, plat, badRow0, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        // Huge voltage 1e20 in Row 6
        std::string badRow6 = "55,55,54,54,53,53,52,52\n1,2,3,4,5,6,7,8\n40,40,40,40,40,40,40,40\n1,2,3,4,5,6,7,8\n"
                              "100,100\n55,54\n1e20,1200\n0,0\n0,0\n0\n42,24\n100,0\n0,0\n0\n0\n0,0,50,0,0\n";
        assert(executeZ790IntelCtlLoadProfile(bus, nullptr, nullptr, plat, badRow6, R8IntelExecutionMode::SafeHardwareWrite).error == -EINVAL);
        // Huge BCLK 1e12 in Row 4 in Replay mode -> must reject cleanly (no UB, no hang!)
        MockEc ec;
        MockSmbus smb;
        bus.ocmbRegs[0x05u] = 100000u; // force external ramp path
        std::string hugeBclk = "55,55,54,54,53,53,52,52\n1,2,3,4,5,6,7,8\n40,40,40,40,40,40,40,40\n1,2,3,4,5,6,7,8\n"
                               "1e12,100\n55,54\n1200,1200\n0,0\n0,0\n0\n42,24\n100,0\n0,0\n0\n0\n0,0,50,0,0\n";
        assert(executeZ790IntelCtlLoadProfile(bus, &ec, &smb, plat, hugeBclk, R8IntelExecutionMode::FaithfulElfReplay).error == -EINVAL);
        assert(ec.i2cWriteCount == 0u);
    }

    // 4. R15 D07 Intel-Only Live -ENODEV Defense-in-Depth Guards on AuthenticAMD (0 HW ops!)
    {
        MockLowLevelBus bus;
        bus.cpuidVendor = "AuthenticAMD";
        bus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x00u))] = 0x46608086u;
        bus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
        MockEc ec;
        MockSmbus smb;

        Z790TimingsAdlConfig cfg;
        assert(executeZ790TimingsAdl(bus, cfg, R8IntelExecutionMode::SafeHardwareWrite).error == -ENODEV);

        Z790AdlTimingsEditRequest editReq;
        editReq.ordinalText = "4";
        editReq.valueText = "2";
        assert(executeZ790AdlTimingsEdit(bus, editReq, R8IntelExecutionMode::SafeHardwareWrite).error == -ENODEV);

        int err = 0;
        (void)formatZ790AdlTimingsReport(bus, 1u, 100u, &err);
        assert(err == -ENODEV);

        const std::array<bool, 4> present{{true, false, false, false}};
        err = 0;
        (void)saveZ790AdlMemProfileCsv(bus, present, 100u, &err);
        assert(err == -ENODEV);

        std::string memCsv = "1,0,0,0\n32";
        for (std::size_t i = 1u; i < z790AdlTimingsDescriptors().size(); ++i) memCsv += ",10";
        memCsv += "\n";
        std::size_t loadedWrites = 99u;
        assert(loadZ790AdlMemProfileCsv(bus, memCsv, 1u, R8IntelExecutionMode::SafeHardwareWrite, 100u, &loadedWrites) == -ENODEV);
        assert(loadedWrites == 0u);

        Z790IntelCtlPlatformState plat;
        plat.physCores = 4;
        plat.pCores = 4;
        plat.eCores = 0;
        plat.logicalCores = 8;
        plat.isMaximus = true;
        plat.isRkl = true;
        plat.currentVcoreMv = 1350u;
        plat.boostLoopRunning = true;

        Z790IntelCtlDomain2Request dom2Req;
        dom2Req.domain2Index = 2u;
        dom2Req.valueText = "42";
        assert(executeZ790IntelCtlDomain2(bus, plat, dom2Req, R8IntelExecutionMode::SafeHardwareWrite).error == -ENODEV);

        const std::string validCsv =
            "55,55,54,54,53,53,52,52\n1,2,3,4,5,6,7,8\n40,40,40,40,40,40,40,40\n1,2,3,4,5,6,7,8\n"
            "100,100\n55,55,54,54\n1300,1300,1300,1300\n1,1,0,0\n0,0,0,0\n1\n50,45\n50,1\n6,5\n10,-20\n15\n0,1,90,2,3\n";
        assert(executeZ790IntelCtlLoadProfile(bus, &ec, &smb, plat, validCsv, R8IntelExecutionMode::SafeHardwareWrite).error == -ENODEV);

        Z790IntelCtlButtonInputs btnIn;
        btnIn.voltageDomainIndex = 0u;
        btnIn.voltageMode = Z790VoltageMode::Manual;
        btnIn.voltageText = "1250";
        btnIn.pRatios = {{"56", "56", "55", "55", "54", "54", "53", "53"}};
        btnIn.pCounts = {{"1", "2", "3", "4", "5", "6", "7", "8"}};
        btnIn.eRatios = {{"42", "42", "41", "41", "40", "40", "39", "39"}};
        btnIn.eCounts = {{"1", "2", "3", "4", "5", "6", "7", "8"}};
        btnIn.domain2Req = dom2Req;
        btnIn.pCoreTargetText = "56";
        btnIn.eCoreTargetText = "42";
        btnIn.ringTargetText = "48";
        btnIn.bclkText = "101.0";
        btnIn.pcieText = "100.0";
        for (unsigned i = 0u; i < 4u; ++i) {
            Z790PerCoreRowInput row;
            row.ratioText = "55";
            row.voltageMvText = "1250";
            row.offsetMvText = "0";
            btnIn.perCoreRows.push_back(row);
        }
        btnIn.profileCsvToLoad = validCsv;
        btnIn.stopLoopAfterThreads = 2u;

        static const Z790IntelCtlButton kLiveButtons[] = {
            Z790IntelCtlButton::PushButton1,
            Z790IntelCtlButton::PushButton2,
            Z790IntelCtlButton::PushButton3,
            Z790IntelCtlButton::PushButton4,
            Z790IntelCtlButton::PushButton5,
            Z790IntelCtlButton::PushButton6,
            Z790IntelCtlButton::PushButton7,
            Z790IntelCtlButton::PushButton8,
            Z790IntelCtlButton::PushButton10,
            Z790IntelCtlButton::PushButton12,
            Z790IntelCtlButton::PushButton14
        };
        for (std::size_t i = 0u; i < sizeof(kLiveButtons) / sizeof(kLiveButtons[0]); ++i) {
            plat.boostLoopRunning = true;
            assert(executeZ790IntelCtlButton(bus, &ec, &smb, plat, kLiveButtons[i], btnIn,
                                             R8IntelExecutionMode::SafeHardwareWrite).error == -ENODEV);
        }

        // ZERO MSR/MMIO/PCI/IO/EC/SMBus ops allowed on AuthenticAMD!
        assert(bus.memReadCount == 0u);
        assert(bus.memWriteHistory.empty());
        assert(bus.pciReadCount == 0u);
        assert(bus.pciWriteCount == 0u);
        assert(bus.msrReadCount == 0u);
        assert(bus.totalMsrWrites == 0u);
        assert(bus.ocmb150Reads == 0u);
        assert(bus.ocmb150Writes == 0u);
        assert(bus.ioEcCount == 0u);
        assert(ec.stopCount == 0u && ec.startCount == 0u && ec.i2cWriteCount == 0u);
        assert(smb.txLog.empty() && smb.writeCallCount == 0 && smb.readBlockCount == 0);

        // Positive sanity check: GenuineIntel still executes normally
        MockLowLevelBus intelBus;
        intelBus.cpuidVendor = "GenuineIntel";
        intelBus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x00u))] = 0x46608086u;
        intelBus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
        const auto okRes = executeZ790TimingsAdl(intelBus, cfg, R8IntelExecutionMode::SafeHardwareWrite);
        assert(okRes.error == 0 && intelBus.pciReadCount > 0u);
    }

    // -----------------------------------------------------------------------
    // R16: W790 / SPR-WS guards on z790-timings-adl & z790-adl-report/edit/csv
    // -----------------------------------------------------------------------
    {
        // 1. SPR-WS (06_8F) rejected upfront by r8RequireIntelGen with 0 PCI/MMIO/OCMB ops!
        MockLowLevelBus sprBus;
        sprBus.cpuidVendor = "GenuineIntel";
        sprBus.cpuidLeaf1Eax = 0x000806F8u; // SPR-WS 06_8F
        sprBus.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x00u))] = 0x09a28086u;

        Z790TimingsAdlConfig cfgAdl;
        cfgAdl.isAdl = true; cfgAdl.isArl = false;
        const auto rSprAdl = executeZ790TimingsAdl(sprBus, cfgAdl, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rSprAdl.error == -ENODEV && rSprAdl.totalMmioReads == 0u);

        Z790TimingsAdlConfig cfgArl;
        cfgArl.isAdl = false; cfgArl.isArl = true;
        const auto rSprArl = executeZ790TimingsAdl(sprBus, cfgArl, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rSprArl.error == -ENODEV && rSprArl.totalMmioReads == 0u);

        int repErr = 0;
        const std::string repStr = formatZ790AdlTimingsReport(sprBus, 1u, 100u, &repErr);
        assert(repErr == -ENODEV && repStr.empty());

        const std::array<bool, 4> ch{{true, false, false, false}};
        const std::string savStr = saveZ790AdlMemProfileCsv(sprBus, ch, 100u, &repErr);
        assert(repErr == -ENODEV && savStr.empty());

        Z790AdlTimingsEditRequest editReq;
        editReq.ordinalText = "0"; editReq.valueText = "32";
        const auto rEditSpr = executeZ790AdlTimingsEdit(sprBus, editReq, R8IntelExecutionMode::SafeHardwareWrite);
        assert(rEditSpr.error == -ENODEV);

        std::string dummyCsv = "1,0,0,0,\n";
        for (int i = 0; i < 44; ++i) dummyCsv += "10,";
        dummyCsv += "\n";
        std::size_t loadWrites = 99u;
        assert(loadZ790AdlMemProfileCsv(sprBus, dummyCsv, 1u, R8IntelExecutionMode::SafeHardwareWrite, 100u, &loadWrites) == -ENODEV);
        assert(loadWrites == 0u);
        assert(sprBus.pciReadCount == 0u && sprBus.memReadCount == 0u &&
               sprBus.ocmb150Writes == 0u && sprBus.ocmb150Reads == 0u);

        // 2. Host-bridge DID guard (even when leaf 1 == 0): blocks 0x09a2, 0x09a0, 0xD700, non-Intel VID with 0 MMIO reads!
        const std::uint32_t badVidDids[] = {0x09a28086u, 0x09a08086u, 0x09b08086u, 0xD7008086u, 0xD7408086u, 0x14d81022u, 0xffffffffu};
        for (std::uint32_t vd : badVidDids) {
            MockLowLevelBus b;
            b.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x00u))] = vd;
            b.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
            const auto r = executeZ790TimingsAdl(b, cfgAdl, R8IntelExecutionMode::SafeHardwareWrite);
            assert(r.error == -ENODEV && r.totalMmioReads == 0u && b.memReadCount == 0u);
        }

        // ARL config rejects ADL DID (0x4660) and accepts ARL DID (0x7D00) + ARL CPUID (06_C6)
        {
            MockLowLevelBus bArlBad;
            bArlBad.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x00u))] = 0x46608086u;
            bArlBad.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
            assert(executeZ790TimingsAdl(bArlBad, cfgArl, R8IntelExecutionMode::SafeHardwareWrite).error == -ENODEV);
            assert(bArlBad.memReadCount == 0u);

            MockLowLevelBus bArlOk;
            bArlOk.cpuidVendor = "GenuineIntel";
            bArlOk.cpuidLeaf1Eax = 0x000C0660u; // ARL 06_C6
            bArlOk.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x00u))] = 0x7D008086u;
            bArlOk.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = 0xfed10001u;
            const auto rArlOk = executeZ790TimingsAdl(bArlOk, cfgArl, R8IntelExecutionMode::SafeHardwareWrite);
            assert(rArlOk.error == 0 && rArlOk.totalMmioReads > 0u);
        }

        // 3. SafeHardwareWrite reg48 == 0 or 0xffffffff on populated host bridge -> -ENODEV (0 MMIO reads)
        for (std::uint32_t bad48 : {0u, 0xffffffffu}) {
            MockLowLevelBus b48;
            b48.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x00u))] = 0x46608086u;
            b48.pci[std::make_tuple(0u, 0u, 0u, std::uint16_t(0x48u))] = bad48;
            const auto r48 = executeZ790TimingsAdl(b48, cfgAdl, R8IntelExecutionMode::SafeHardwareWrite);
            assert(r48.error == -ENODEV && r48.totalMmioReads == 0u && b48.memReadCount == 0u);
        }

        // 4. Non-zero OCMB completion code rejected with -ENODEV on ADL (06_B7)
        {
            MockLowLevelBus bCc;
            bCc.cpuidVendor = "GenuineIntel";
            bCc.cpuidLeaf1Eax = 0x000B0671u; // RPL 06_B7
            bCc.forceOcmbReadHi = 0x01u;     // non-zero OCMB completion code
            int ccErr = 0;
            const std::string ccRep = formatZ790AdlTimingsReport(bCc, 1u, 100u, &ccErr);
            assert(ccErr == -ENODEV && ccRep.empty());
            const auto ccEdit = executeZ790AdlTimingsEdit(bCc, editReq, R8IntelExecutionMode::SafeHardwareWrite);
            assert(ccEdit.error == -ENODEV);
        }
    }
}

} // namespace

int main() {
    testCatalogAndRegistry();
    testW790FirstApplyAndRefresh();
    testW890AllElevenPartials();
    testZ790TimingsAdlAll109Rows();
    testZ790AdlTimingsTwoPartials();
    testZ790IntelCtlButtonsAndDomain2();
    testR10Wave2GapsFixes();

    // Final hard assertion: EVERY SINGLE ONE of the 117 Intel partial IDs was explicitly verified!
    const auto &catalog = r8IntelPartialCatalog();
    assert(gVerifiedIds.size() == 117u);
    assert(gVerifiedIds.size() == catalog.size());
    for (const auto &item : catalog) {
        assert(gVerifiedIds.count(item.id) == 1u);
    }

    std::cout << "r8_intel_gaps_core_test: ALL 117/117 Intel partial gaps + R10 Wave 2 fixes verified PASS "
                 "(W790 1/1, W890 11/11, Z790 105/105; replay + safe + failure/abort/clamp modes)\n";
    return 0;
}
