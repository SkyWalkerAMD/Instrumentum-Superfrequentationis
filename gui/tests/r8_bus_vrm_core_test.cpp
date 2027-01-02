// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "hardware.h"
#include "r8_bus_vrm.h"
#include "r9_live_transport.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;

namespace {

bool approxEqual(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls_;
        if (cancelAtCall_ > 0 && delayCalls_ >= cancelAtCall_) return -ECANCELED;
        now_ += us;
        return 0;
    }
    unsigned delayCalls() const { return delayCalls_; }
    void setCancelAtCall(unsigned n) { cancelAtCall_ = n; }
    void reset() { now_ = 0; delayCalls_ = 0; cancelAtCall_ = 0; }

private:
    std::uint64_t now_ = 0;
    unsigned delayCalls_ = 0;
    unsigned cancelAtCall_ = 0;
};

struct MemOp {
    bool write;
    std::uint64_t phys;
    int width;
    std::uint64_t value;
};

struct IoOp {
    bool write;
    std::uint16_t port;
    int width;
    std::uint32_t value;
};

struct PciOp {
    bool write;
    unsigned bus, dev, fn;
    std::uint16_t off;
    int width;
    std::uint32_t value;
};

struct MsrOp {
    bool write;
    unsigned cpu;
    std::uint32_t reg;
    std::uint64_t value;
};

// Deterministic programmable mock low-level bus with optional ACPI EC 0x66/0x62
// state machine, DW_apb_i2c responder, and PCH SMBus responder.
class MockLowLevelBus final : public R8LowLevelBus {
public:
    MockClock clk;
    int checkpointErr = 0;
    int forceMemErr = 0;
    int forceIoErr = 0;
    int forcePciErr = 0;
    int forceMsrErr = 0;
    int failMemWriteAt = 0;
    int failIoWriteAt = 0;
    int memWriteCounter = 0;
    int ioWriteCounter = 0;

    std::vector<MemOp> memLog;
    std::vector<IoOp> ioLog;
    std::vector<PciOp> pciLog;
    std::vector<MsrOp> msrLog;

    std::map<std::uint64_t, std::uint64_t> mem;
    std::map<std::uint64_t, std::vector<std::uint64_t>> memSeq;
    std::map<std::uint64_t, std::size_t> memSeqIdx;
    std::map<std::uint16_t, std::uint32_t> io;
    std::map<std::uint16_t, std::vector<std::uint32_t>> ioSeq;
    std::map<std::uint16_t, std::size_t> ioSeqIdx;
    std::map<std::uint64_t, std::uint32_t> pci;
    std::map<std::uint32_t, std::uint64_t> msr;
    std::map<std::uint32_t, std::vector<std::uint64_t>> msrSeq;
    std::map<std::uint32_t, std::size_t> msrSeqIdx;

    // Optional EC port 0x66/0x62 banked RAM emulator.
    bool ecMode = false;
    bool ecIbfStuck = false;
    bool ecObfNeverReady = false;
    unsigned ecIbfBusyPollsRemaining = 0;
    unsigned ecObfMissPollsRemaining = 0;
    std::uint8_t ecBank = 0;
    std::uint8_t ecCmd = 0;
    std::uint8_t ecPhase = 0;
    std::uint8_t ecReg = 0;
    std::uint8_t ecPendingRead = 0;
    bool ecObfReady = false;
    std::map<std::uint16_t, std::uint8_t> ecRam; // (bank << 8) | reg
    std::vector<std::uint8_t> ecMailboxStatusScript;
    std::size_t ecMailboxStatusIdx = 0;
    std::vector<std::uint8_t> ecSmbBlockReadResponse;
    std::vector<std::pair<std::uint16_t, std::uint8_t>> ecRamWrites; // (bank<<8|reg, val)
    int failEcBank4Val2 = 0;

    static std::uint64_t pciKey(unsigned b, unsigned d, unsigned f, std::uint16_t off) {
        return (static_cast<std::uint64_t>(b) << 24) |
               (static_cast<std::uint64_t>(d) << 16) |
               (static_cast<std::uint64_t>(f) << 12) | off;
    }

    static std::uint16_t ecKey(std::uint8_t bank, std::uint8_t reg) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | reg);
    }

    int checkpoint() const override { return checkpointErr; }

    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        out = 0;
        if (forceIoErr != 0) return forceIoErr;
        if (ecMode && (port == 0x66 || port == 0x62)) {
            if (port == 0x66) {
                std::uint32_t st = 0;
                if (ecIbfStuck) {
                    st |= 0x02u;
                } else if (ecIbfBusyPollsRemaining > 0) {
                    --ecIbfBusyPollsRemaining;
                    st |= 0x02u;
                }
                if (ecObfReady && !ecObfNeverReady) {
                    if (ecObfMissPollsRemaining > 0) {
                        --ecObfMissPollsRemaining;
                    } else {
                        st |= 0x01u;
                    }
                }
                out = st;
            } else {
                out = ecPendingRead;
                ecObfReady = false;
            }
            ioLog.push_back(IoOp{false, port, width, out});
            return 0;
        }
        auto seqIt = ioSeq.find(port);
        if (seqIt != ioSeq.end() && !seqIt->second.empty()) {
            std::size_t &idx = ioSeqIdx[port];
            out = seqIt->second[idx < seqIt->second.size() ? idx++ : seqIt->second.size() - 1u];
        } else {
            auto it = io.find(port);
            if (it != io.end()) out = it->second;
        }
        ioLog.push_back(IoOp{false, port, width, out});
        return 0;
    }

    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        ++ioWriteCounter;
        ioLog.push_back(IoOp{true, port, width, value});
        if (forceIoErr != 0) return forceIoErr;
        if (failIoWriteAt > 0 && ioWriteCounter == failIoWriteAt) return -EIO;
        if (ecMode && (port == 0x66 || port == 0x62)) {
            const std::uint8_t b = static_cast<std::uint8_t>(value & 0xffu);
            if (port == 0x66) {
                ecCmd = b;
                ecPhase = 1;
                return 0;
            }
            if (ecCmd == 0x80 && ecPhase == 1) {
                ecReg = b;
                if (ecBank == 0 && ecReg == 0x01 && !ecMailboxStatusScript.empty()) {
                    ecPendingRead = ecMailboxStatusScript[
                        ecMailboxStatusIdx < ecMailboxStatusScript.size()
                            ? ecMailboxStatusIdx++
                            : ecMailboxStatusScript.size() - 1u];
                } else {
                    auto it = ecRam.find(ecKey(ecBank, ecReg));
                    ecPendingRead = (it != ecRam.end()) ? it->second : 0u;
                }
                ecObfReady = true;
                ecPhase = 0;
                return 0;
            }
            if (ecCmd == 0x81 && ecPhase == 1) {
                ecReg = b;
                ecPhase = 2;
                return 0;
            }
            if (ecCmd == 0x81 && ecPhase == 2) {
                if (ecReg == 0xff) {
                    ecBank = b;
                } else {
                    if (failEcBank4Val2 != 0 && ecBank == 4 && ecReg == 0 && b == 2) {
                        ecPhase = 0;
                        return failEcBank4Val2;
                    }
                    ecRam[ecKey(ecBank, ecReg)] = b;
                    ecRamWrites.push_back(std::make_pair(ecKey(ecBank, ecReg), b));
                    if (ecBank == 0 && ecReg == 0x00 && b == 0x0bu && !ecSmbBlockReadResponse.empty()) {
                        for (std::size_t i = 0; i < ecSmbBlockReadResponse.size(); ++i) {
                            ecRam[ecKey(0u, static_cast<std::uint8_t>(0x04u + i))] =
                                ecSmbBlockReadResponse[i];
                        }
                    }
                }
                ecPhase = 0;
                return 0;
            }
            return 0;
        }
        io[port] = value;
        return 0;
    }

    int ecRead(std::uint8_t index, std::uint8_t &out) override {
        (void)index;
        out = 0;
        return -ENOTSUP;
    }

    int ecWrite(std::uint8_t index, std::uint8_t value) override {
        (void)index;
        (void)value;
        return -ENOTSUP;
    }

    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        out = 0;
        if (forceMemErr != 0) return forceMemErr;
        auto seqIt = memSeq.find(phys);
        if (seqIt != memSeq.end() && !seqIt->second.empty()) {
            std::size_t &idx = memSeqIdx[phys];
            out = seqIt->second[idx < seqIt->second.size() ? idx++ : seqIt->second.size() - 1u];
        } else {
            auto it = mem.find(phys);
            if (it != mem.end()) out = it->second;
        }
        memLog.push_back(MemOp{false, phys, width, out});
        return 0;
    }

    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        ++memWriteCounter;
        memLog.push_back(MemOp{true, phys, width, value});
        if (forceMemErr != 0) return forceMemErr;
        if (failMemWriteAt > 0 && memWriteCounter == failMemWriteAt) return -EIO;
        mem[phys] = value;
        return 0;
    }

    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        out = 0;
        if (forcePciErr != 0) return forcePciErr;
        auto it = pci.find(pciKey(bus, dev, fn, off));
        if (it != pci.end()) out = it->second;
        pciLog.push_back(PciOp{false, bus, dev, fn, off, width, out});
        return 0;
    }

    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        pciLog.push_back(PciOp{true, bus, dev, fn, off, width, value});
        if (forcePciErr != 0) return forcePciErr;
        pci[pciKey(bus, dev, fn, off)] = value;
        return 0;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        out = 0;
        if (forceMsrErr != 0) return forceMsrErr;
        auto seqIt = msrSeq.find(reg);
        if (seqIt != msrSeq.end() && !seqIt->second.empty()) {
            std::size_t &idx = msrSeqIdx[reg];
            out = seqIt->second[idx < seqIt->second.size() ? idx++ : seqIt->second.size() - 1u];
        } else {
            auto it = msr.find(reg);
            if (it != msr.end()) out = it->second;
        }
        msrLog.push_back(MsrOp{false, cpu, reg, out});
        return 0;
    }

    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        msrLog.push_back(MsrOp{true, cpu, reg, value});
        if (forceMsrErr != 0) return forceMsrErr;
        msr[reg] = value;
        return 0;
    }

    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        (void)cpu;
        (void)leaf;
        (void)subleaf;
        return CpuIdReply{};
    }

    R8Clock &clock() override { return clk; }
};

// Programmable paged VRM register-bank mock implementing R8SmbusI2cTransport + R8EcTransport
// for fast, crystal-clear VRM controller verification (and nesting / leak detection).
struct SmbTraceEntry {
    std::string op;
    std::uint8_t addr;
    std::uint8_t cmd;
    std::uint8_t page;
    std::uint32_t val;
    std::vector<std::uint8_t> block;
};

class MockVrmEnv final : public R8SmbusI2cTransport, public R8EcTransport {
public:
    bool refCountedArbitration = true;
    unsigned stopDepth = 0;
    unsigned stopWrites = 0;
    unsigned startWrites = 0;
    int failStopEc = 0;
    int failStartEc = 0;
    int failBusOpAt = 0;
    int busOpCount = 0;

    std::map<std::uint8_t, R8BusProbeStatus> probeMap;
    std::map<std::uint8_t, std::uint8_t> currentPage; // addr -> page
    std::map<std::uint32_t, std::uint8_t> regs8;      // (addr<<16)|(page<<8)|reg
    std::map<std::uint32_t, std::uint16_t> regs16;
    std::map<std::uint32_t, std::uint32_t> regs32;
    std::map<std::uint32_t, std::vector<std::uint8_t>> blocks;
    std::map<std::uint8_t, int> failReadWordByCmd;
    std::map<std::uint16_t, std::uint8_t> ecRam;      // (bank<<8)|offset
    std::vector<SmbTraceEntry> trace;
    std::vector<bool> ecStoppedAtOp; // records whether EC was stopped during each bus op

    static std::uint32_t key(std::uint8_t addr, std::uint8_t page, std::uint8_t reg) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) | reg;
    }

    void setReg8(std::uint8_t addr, std::uint8_t page, std::uint8_t reg, std::uint8_t v) {
        regs8[key(addr, page, reg)] = v;
    }
    void setReg16(std::uint8_t addr, std::uint8_t page, std::uint8_t reg, std::uint16_t v) {
        regs16[key(addr, page, reg)] = v;
    }
    void setReg32(std::uint8_t addr, std::uint8_t page, std::uint8_t reg, std::uint32_t v) {
        regs32[key(addr, page, reg)] = v;
    }
    std::uint8_t getReg8(std::uint8_t addr, std::uint8_t page, std::uint8_t reg) const {
        auto it = regs8.find(key(addr, page, reg));
        return it != regs8.end() ? it->second : 0u;
    }
    std::uint16_t getReg16(std::uint8_t addr, std::uint8_t page, std::uint8_t reg) const {
        auto it = regs16.find(key(addr, page, reg));
        return it != regs16.end() ? it->second : 0u;
    }
    std::uint32_t getReg32(std::uint8_t addr, std::uint8_t page, std::uint8_t reg) const {
        auto it = regs32.find(key(addr, page, reg));
        return it != regs32.end() ? it->second : 0u;
    }

    // R8EcTransport
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        auto it = ecRam.find(static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | offset));
        out = (it != ecRam.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ecRam[static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | offset)] = value;
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t lo = 0, hi = 0;
        (void)readEcRamByte(bank, offset, lo);
        (void)readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        out = static_cast<std::uint16_t>(lo) | static_cast<std::uint16_t>(static_cast<std::uint16_t>(hi) << 8);
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        (void)writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xffu));
        return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), static_cast<std::uint8_t>(value >> 8));
    }
    int stopEc() override {
        if (failStopEc != 0) return failStopEc;
        if (!refCountedArbitration) {
            ++stopWrites;
            ++stopDepth;
            return 0;
        }
        if (stopDepth == 0) ++stopWrites;
        ++stopDepth;
        return 0;
    }
    int startEc() override {
        if (failStartEc != 0) {
            if (stopDepth > 0) --stopDepth;
            return failStartEc;
        }
        if (!refCountedArbitration) {
            ++startWrites;
            if (stopDepth > 0) --stopDepth;
            return 0;
        }
        if (stopDepth == 0) return -EPROTO;
        if (stopDepth > 1) {
            --stopDepth;
            return 0;
        }
        stopDepth = 0;
        ++startWrites;
        return 0;
    }
    int readEcI2c(std::uint8_t addr, std::uint8_t reg, std::uint8_t *buf, std::size_t len) override {
        return readBlock(addr, &reg, 1, buf, len, nullptr);
    }
    int writeEcI2c(std::uint8_t addr, std::uint8_t reg, const std::uint8_t *buf, std::size_t len) override {
        return writeBlock(addr, &reg, 1, buf, len, nullptr);
    }

    // R8SmbusI2cTransport
    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag = nullptr) override {
        if (diag) *diag = R8BusStatus{};
        auto it = probeMap.find(address);
        const R8BusProbeStatus st = (it != probeMap.end()) ? it->second : R8BusProbeStatus::Miss;
        if (diag && st == R8BusProbeStatus::BusError) diag->error = -ETIMEDOUT;
        return st;
    }

    int nextOpCheck() {
        ++busOpCount;
        ecStoppedAtOp.push_back(stopDepth > 0 && (!refCountedArbitration ? (stopWrites > startWrites) : true));
        if (failBusOpAt > 0 && busOpCount == failBusOpAt) return -EIO;
        return 0;
    }

    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *diag = nullptr) override {
        (void)diag;
        out = 0;
        const int rc = nextOpCheck();
        if (rc != 0) return rc;
        const std::uint8_t pg = currentPage[address];
        out = getReg8(address, pg, command);
        trace.push_back(SmbTraceEntry{"rd8", address, command, pg, out, {}});
        return 0;
    }

    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *diag = nullptr) override {
        (void)diag;
        const int rc = nextOpCheck();
        if (rc != 0) return rc;
        if (command == 0x00 || command == 0xef) currentPage[address] = value;
        const std::uint8_t pg = currentPage[address];
        regs8[key(address, pg, command)] = value;
        trace.push_back(SmbTraceEntry{"wr8", address, command, pg, value, {}});
        return 0;
    }

    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, R8BusStatus *diag = nullptr) override {
        (void)diag;
        out = 0;
        const int rc = nextOpCheck();
        if (rc != 0) return rc;
        const auto fit = failReadWordByCmd.find(command);
        if (fit != failReadWordByCmd.end() && fit->second != 0) return fit->second;
        const std::uint8_t pg = currentPage[address];
        out = getReg16(address, pg, command);
        trace.push_back(SmbTraceEntry{"rd16", address, command, pg, out, {}});
        return 0;
    }

    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, R8BusStatus *diag = nullptr) override {
        (void)diag;
        const int rc = nextOpCheck();
        if (rc != 0) return rc;
        const std::uint8_t pg = currentPage[address];
        regs16[key(address, pg, command)] = value;
        trace.push_back(SmbTraceEntry{"wr16", address, command, pg, value, {}});
        return 0;
    }

    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag = nullptr) override {
        (void)diag;
        if (!cmd || cmdLen != 1 || !out || outLen == 0 || outLen > 32) return -EINVAL;
        const int rc = nextOpCheck();
        if (rc != 0) return rc;
        const std::uint8_t pg = currentPage[address];
        const auto bit = blocks.find(key(address, pg, cmd[0]));
        if (bit != blocks.end()) {
            for (std::size_t i = 0; i < outLen; ++i) {
                out[i] = (i < bit->second.size()) ? bit->second[i] : 0u;
            }
            trace.push_back(SmbTraceEntry{"rdblk", address, cmd[0], pg, 0u, {out, out + outLen}});
            return 0;
        }
        if (outLen > 4) return -EINVAL;
        const std::uint32_t v = getReg32(address, pg, cmd[0]);
        for (std::size_t i = 0; i < outLen; ++i) {
            out[i] = static_cast<std::uint8_t>((v >> (i * 8u)) & 0xffu);
        }
        trace.push_back(SmbTraceEntry{"rdblk", address, cmd[0], pg, v, {out, out + outLen}});
        return 0;
    }

    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag = nullptr) override {
        (void)diag;
        if (!cmd || cmdLen != 1 || !data || dataLen == 0 || dataLen > 32) return -EINVAL;
        const int rc = nextOpCheck();
        if (rc != 0) return rc;
        const std::uint8_t pg = currentPage[address];
        if (dataLen != 4) {
            blocks[key(address, pg, cmd[0])].assign(data, data + dataLen);
            trace.push_back(SmbTraceEntry{"wrblk", address, cmd[0], pg, 0u, {data, data + dataLen}});
            return 0;
        }
        const std::uint32_t v =
            static_cast<std::uint32_t>(data[0]) |
            (static_cast<std::uint32_t>(data[1]) << 8) |
            (static_cast<std::uint32_t>(data[2]) << 16) |
            (static_cast<std::uint32_t>(data[3]) << 24);
        // Emulate Infineon MFR 0xcd query ({0,0,0,0x20}) without overwriting stored reply!
        if (cmd[0] == 0xcdu && data[0] == 0x00u && data[1] == 0x00u && data[2] == 0x00u && data[3] == 0x20u) {
            trace.push_back(SmbTraceEntry{"wrblk", address, cmd[0], pg, v, {data, data + 4}});
            return 0;
        }
        if (cmd[0] == 0xcdu && data[0] == 0x01u) {
            const std::uint32_t stored =
                (static_cast<std::uint32_t>(data[2]) << 16) |
                (static_cast<std::uint32_t>(data[3]) << 24);
            regs32[key(address, pg, cmd[0])] = stored;
            trace.push_back(SmbTraceEntry{"wrblk", address, cmd[0], pg, v, {data, data + 4}});
            return 0;
        }
        regs32[key(address, pg, cmd[0])] = v;
        trace.push_back(SmbTraceEntry{"wrblk", address, cmd[0], pg, v, {data, data + 4}});
        return 0;
    }

    int resetController() override { return 0; }
};

// ===========================================================================
// Group 1: Safe MMIO base+offset + 64-bit full-width fidelity
// ===========================================================================
void testSafeMmioWindow() {
    MockLowLevelBus bus;
    const std::uint64_t kBase = 0x000002000029b000ULL;
    R8SafeMmioWindow mmio(bus, kBase, 0x1000);

    // 8/16/32/64-bit writes must ALWAYS add base + offset and preserve all 64 bits.
    assert(mmio.write8(0x04, 0xab) == 0);
    assert(mmio.write16(0x08, 0xcdef) == 0);
    assert(mmio.write32(0x10, 0xdeadbeefu) == 0);
    const std::uint64_t full64 = 0x1122334455667788ULL;
    assert(mmio.write64(0x18, full64) == 0);

    assert(bus.memLog.size() == 4);
    for (const auto &op : bus.memLog) {
        assert(op.write);
        assert(op.phys >= kBase && op.phys < kBase + 0x1000);
    }
    assert(bus.memLog[3].phys == kBase + 0x18);
    assert(bus.memLog[3].width == 8);
    assert(bus.memLog[3].value == full64); // No 32-bit truncation!

    std::uint8_t r8 = 0;
    std::uint16_t r16 = 0;
    std::uint32_t r32 = 0;
    std::uint64_t r64 = 0;
    assert(mmio.read8(0x04, r8) == 0 && r8 == 0xab);
    assert(mmio.read16(0x08, r16) == 0 && r16 == 0xcdef);
    assert(mmio.read32(0x10, r32) == 0 && r32 == 0xdeadbeefu);
    assert(mmio.read64(0x18, r64) == 0 && r64 == full64);

    // Bounds & overflow guards.
    r64 = 0x9999ULL;
    assert(mmio.read64(0x0ff9, r64) == -EINVAL && r64 == 0); // crosses windowSize 0x1000
    assert(mmio.write32(0x1000, 1) == -EINVAL);
    R8SafeMmioWindow highMmio(bus, 0xfffffffffffffff0ULL, 0);
    assert(highMmio.write64(0x20, 1) == -EINVAL); // base + offset overflow

    // Cancellation checkpoint stops access before hitting bus.
    const std::size_t beforeCancel = bus.memLog.size();
    bus.checkpointErr = -ECANCELED;
    assert(mmio.write32(0x10, 0x42) == -ECANCELED);
    assert(bus.memLog.size() == beforeCancel);
    bus.checkpointErr = 0;

    // MCHBAR resolution (non-NVL 32-bit vs NVL 64-bit, plus invalid 0/0xffffffff).
    bus.pci[MockLowLevelBus::pciKey(0, 0, 0, 0x48)] = 0xfed10001u;
    bus.pci[MockLowLevelBus::pciKey(0, 0, 0, 0x4c)] = 0x00000002u;
    std::uint64_t mchbar = 0;
    assert(R8SafeMmioWindow::resolveMchbar(bus, false, mchbar) == 0);
    assert(mchbar == 0x00000000fed10000ULL);
    assert(R8SafeMmioWindow::resolveMchbar(bus, true, mchbar) == 0);
    assert(mchbar == 0x00000002fed10000ULL);

    bus.pci[MockLowLevelBus::pciKey(0, 0, 0, 0x48)] = 0xffffffffu;
    assert(R8SafeMmioWindow::resolveMchbar(bus, true, mchbar) == -ENODEV && mchbar == 0);
}

// ===========================================================================
// Group 2: R8EcPortTransport & R8EcSmbusTransport
// ===========================================================================
void testEcPortAndSmbusTransport() {
    // 2a. Banked EC RAM read/write, word bounds, finite IBF/OBF timeout, cancel.
    {
        MockLowLevelBus bus;
        bus.ecMode = true;
        bus.ecIbfBusyPollsRemaining = 2;
        bus.ecObfMissPollsRemaining = 3; // 1 consumed by post-offset waitIbfClear() + 2 by waitObfRead()
        bus.ecRam[MockLowLevelBus::ecKey(2, 0x0b)] = 0x5a;
        bus.ecRam[MockLowLevelBus::ecKey(2, 0x0c)] = 0xa5;

        R8EcPortConfig cfg;
        cfg.limits.maxStatusPolls = 10;
        cfg.limits.pollDelayUs = 10;
        cfg.limits.maxObfRetries = 4;
        cfg.maxReadReissues = 3;
        R8EcPortTransport ec(bus, cfg);

        std::uint8_t b = 0;
        assert(ec.readEcRamByte(2, 0x0b, b) == 0 && b == 0x5a);
        assert(bus.clk.nowUs() == 20 + 60); // 2 IBF delays (20us) + 2 OBF delays (60us)

        // D00-04 regression: verify waitIbfClear() runs AFTER writing 0x62 offset and BEFORE reading OBF!
        {
            MockLowLevelBus bus2;
            bus2.ecMode = true;
            bus2.ecRam[MockLowLevelBus::ecKey(2, 0x0b)] = 0x3cu;
            R8EcPortTransport ec2(bus2, cfg);
            std::uint8_t out2 = 0;
            assert(ec2.readEcRamByte(2, 0x0b, out2) == 0 && out2 == 0x3cu);
            // After last 0x62 write (offset), there must be at least 2 status reads (0x66):
            // waitIbfClear() then waitObfRead() before the final 0x62 data read.
            std::size_t lastOffsetWr = 0;
            for (std::size_t idx = 0; idx < bus2.ioLog.size(); ++idx) {
                if (bus2.ioLog[idx].write && bus2.ioLog[idx].port == 0x62u) lastOffsetWr = idx;
            }
            unsigned postOffsetStatusReads = 0;
            for (std::size_t idx = lastOffsetWr + 1u; idx < bus2.ioLog.size(); ++idx) {
                if (!bus2.ioLog[idx].write && bus2.ioLog[idx].port == 0x66u) ++postOffsetStatusReads;
                if (!bus2.ioLog[idx].write && bus2.ioLog[idx].port == 0x62u) break;
            }
            assert(postOffsetStatusReads >= 2u);
        }

        std::uint16_t w = 0;
        assert(ec.readEcRamWord(2, 0x0b, w) == 0 && w == 0xa55au);
        assert(ec.readEcRamWord(2, 0xff, w) == -EINVAL && w == 0);
        assert(ec.writeEcRamWord(2, 0xff, 0x1234) == -EINVAL);

        assert(ec.writeEcRamWord(3, 0x10, 0xbeef) == 0);
        assert(bus.ecRam[MockLowLevelBus::ecKey(3, 0x10)] == 0xef);
        assert(bus.ecRam[MockLowLevelBus::ecKey(3, 0x11)] == 0xbe);

        // clearEcVrmFlag clears bit 6 of EC[0,0x40] only.
        bus.ecRam[MockLowLevelBus::ecKey(0, 0x40)] = 0xf5;
        assert(ec.clearEcVrmFlag() == 0);
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x40)] == 0xb5);

        // IBF stuck -> bounded -ETIMEDOUT (never infinite spin!).
        bus.ecIbfStuck = true;
        b = 0x77;
        assert(ec.readEcRamByte(0, 0x01, b) == -ETIMEDOUT && b == 0);
        bus.ecIbfStuck = false;

        // OBF never ready -> bounded -ETIMEDOUT across maxReadReissues (never infinite retry!).
        bus.ecObfNeverReady = true;
        b = 0x77;
        assert(ec.readEcRamByte(0, 0x01, b) == -ETIMEDOUT && b == 0);
        bus.ecObfNeverReady = false;

        // Clock cancellation during busy poll.
        bus.ecIbfStuck = true;
        bus.clk.reset();
        bus.clk.setCancelAtCall(2);
        assert(ec.writeEcRamByte(0, 0x02, 0x99) == -ECANCELED);
    }

    // 2b. Ref-counted R8EcArbitrationGuard nesting (Safe vs FaithfulElfReplay) & resumeError.
    {
        MockLowLevelBus bus;
        bus.ecMode = true;
        R8EcPortTransport ec(bus);

        assert(ec.startEc() == -EPROTO); // unbalanced startEc rejected!
        int resumeErr = 0;
        {
            R8EcArbitrationGuard g1(&ec, &resumeErr);
            assert(g1.acquireError() == 0 && g1.held());
            assert(ec.stopDepth() == 1 && ec.stopWriteCount() == 1 && ec.startWriteCount() == 0);
            {
                R8EcArbitrationGuard g2(&ec, &resumeErr);
                assert(ec.stopDepth() == 2 && ec.stopWriteCount() == 1 && ec.startWriteCount() == 0);
                {
                    R8EcArbitrationGuard g3(&ec, &resumeErr);
                    assert(ec.stopDepth() == 3 && ec.stopWriteCount() == 1 && ec.startWriteCount() == 0);
                }
                // Innermost release MUST NOT re-enable EC polling!
                assert(ec.stopDepth() == 2 && ec.startWriteCount() == 0);
                assert(bus.ecRam[MockLowLevelBus::ecKey(4, 0)] == 0x00);
            }
            assert(ec.stopDepth() == 1 && ec.startWriteCount() == 0);
            assert(bus.ecRam[MockLowLevelBus::ecKey(4, 0)] == 0x00);
        }
        assert(resumeErr == 0 && ec.stopDepth() == 0);
        assert(ec.stopWriteCount() == 1 && ec.startWriteCount() == 1);
        assert(bus.ecRam[MockLowLevelBus::ecKey(4, 0)] == 0x02);

        // Resume error surfaced through resumeErrorOut without throwing.
        bus.failEcBank4Val2 = -EIO;
        resumeErr = 0;
        {
            R8EcArbitrationGuard g(&ec, &resumeErr);
            assert(g.acquireError() == 0);
        }
        assert(resumeErr == -EIO && ec.stopDepth() == 0);

        // FaithfulElfReplay witnesses flat unnested premature EC resume.
        bus.failEcBank4Val2 = 0;
        R8EcPortConfig repCfg;
        repCfg.mode = R8ExecutionMode::FaithfulElfReplay;
        R8EcPortTransport ecReplay(bus, repCfg);
        {
            R8EcArbitrationGuard outer(&ecReplay);
            {
                R8EcArbitrationGuard inner(&ecReplay);
            }
            assert(ecReplay.startWriteCount() == 1);
            assert(bus.ecRam[MockLowLevelBus::ecKey(4, 0)] == 0x02); // prematurely resumed!
        }
        assert(ecReplay.startWriteCount() == 2);
    }

    // 2c. Rd_EC_I2C_Cmd (0x31), Wr_EC_I2C_Cmd (0x30), poll-51/poll-52 Safe vs Replay, & probe.
    {
        MockLowLevelBus bus;
        bus.ecMode = true;
        // Ready on exact poll #51 (index 50): 50 zeros then 0x80.
        bus.ecMailboxStatusScript.assign(50, 0x00);
        bus.ecMailboxStatusScript.push_back(0x80);
        bus.ecRam[MockLowLevelBus::ecKey(0, 0x04)] = 0x11;
        bus.ecRam[MockLowLevelBus::ecKey(0, 0x05)] = 0x22;
        bus.ecRam[MockLowLevelBus::ecKey(0, 0x06)] = 0x33;
        bus.ecRam[MockLowLevelBus::ecKey(0, 0x07)] = 0x44;

        R8EcPortTransport ecSafe(bus);
        std::uint8_t out[4] = {0, 0, 0, 0};
        R8EcMailboxDiag diag;
        assert(ecSafe.readEcI2cWithDiag(0x40, 0x01, out, 4, &diag) == 0);
        assert(diag.launches == 1 && diag.polls == 51 && !diag.poll51Reissued);
        assert(out[0] == 0x11 && out[1] == 0x22 && out[2] == 0x33 && out[3] == 0x44);
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x00)] == 0x31); // Rd_EC_I2C_Cmd opcode
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x24)] == 0x00); // cleared on exit!

        // Same poll-51 transcript in FaithfulElfReplay witnesses reissue (bounded!).
        bus.ecMailboxStatusIdx = 0;
        bus.ecMailboxStatusScript.push_back(0x80); // ready immediately on launch 2
        R8EcPortConfig repCfg;
        repCfg.mode = R8ExecutionMode::FaithfulElfReplay;
        R8EcPortTransport ecRep(bus, repCfg);
        assert(ecRep.readEcI2cWithDiag(0x40, 0x01, out, 4, &diag) == 0);
        assert(diag.poll51Reissued && diag.launches == 2);

        // Timeout (bit 7 never set): Safe returns -ETIMEDOUT & zeroes out; Replay falls through.
        bus.ecMailboxStatusIdx = 0;
        bus.ecMailboxStatusScript.assign(60, 0x00);
        std::memset(out, 0xaa, sizeof(out));
        assert(ecSafe.readEcI2cWithDiag(0x40, 0x01, out, 4, &diag) == -ETIMEDOUT);
        assert(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 0);
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x24)] == 0x00); // still cleared on timeout!

        bus.ecMailboxStatusIdx = 0;
        assert(ecRep.readEcI2cWithDiag(0x40, 0x01, out, 4, &diag) == 0);
        assert(diag.fellThroughOnTimeout);

        // Error status bits (0x85) -> -EIO in Safe mode.
        bus.ecMailboxStatusIdx = 0;
        bus.ecMailboxStatusScript = {0x85};
        assert(ecSafe.readEcI2cWithDiag(0x40, 0x01, out, 4, &diag) == -EIO);

        // Wr_EC_I2C_Cmd (0x30) + bounds guard (> 32 rejected!).
        bus.ecMailboxStatusIdx = 0;
        bus.ecMailboxStatusScript = {0x80};
        const std::uint8_t wrData[4] = {0xaa, 0xbb, 0xcc, 0xdd};
        assert(ecSafe.writeEcI2cWithDiag(0x40, 0x02, wrData, 4, &diag) == 0);
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x00)] == 0x30);
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x04)] == 0xaa);
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x07)] == 0xdd);
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x24)] == 0x00);
        std::uint8_t bigBuf[33] = {};
        assert(ecSafe.readEcI2c(0x40, 0x01, bigBuf, 33) == -EINVAL);
        assert(ecSafe.writeEcI2c(0x40, 0x01, bigBuf, 33) == -EINVAL);
        assert(ecSafe.readEcI2c(0x40, 0x01, bigBuf, 0) == -EINVAL);

        // R8EcSmbusTransport probeAddress (Hit / Miss / BusError) & SMBus block (0x0a).
        R8EcSmbusTransport ecSmb(ecSafe);
        bus.ecMailboxStatusIdx = 0;
        bus.ecMailboxStatusScript = {0x80};
        assert(ecSmb.probeAddress(0x42) == R8BusProbeStatus::Hit);
        bus.ecMailboxStatusIdx = 0;
        bus.ecMailboxStatusScript = {0x84};
        assert(ecSmb.probeAddress(0x42) == R8BusProbeStatus::Miss);
        bus.ecMailboxStatusIdx = 0;
        bus.ecMailboxStatusScript.assign(60, 0x00);
        assert(ecSmb.probeAddress(0x42) == R8BusProbeStatus::BusError);

        bus.ecMailboxStatusIdx = 0;
        bus.ecMailboxStatusScript = {0x80};
        assert(ecSmb.writeSmbusBlock(0x40, 0xfd, wrData, 4) == 0);
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x00)] == 0x0a);
    }
}

// ===========================================================================
// Group 3: R8NvlI2cMaster (Synopsys DW_apb_i2c, PCI 80:15.2, BAR0 0x2000029b000)
// ===========================================================================
void testNvlI2cMaster() {
    const std::uint64_t kBar = R8NvlI2cMasterConfig::DefaultMmioBase;

    // 3a. PCI setup (Safe vs Replay PCI 0x04 quirk) + config_i2c + base+offset verification.
    {
        MockLowLevelBus bus;
        bus.pci[MockLowLevelBus::pciKey(0x80, 0x15, 2, 0x10)] = 0x12345004u;
        bus.pci[MockLowLevelBus::pciKey(0x80, 0x15, 2, 0x04)] = 0x00100004u; // BusMaster set
        bus.mem[kBar + 0x6c] = 0x01u; // IC_ENABLE initially on
        bus.mem[kBar + 0x9c] = 0x00u; // IC_ENABLE_STATUS disables immediately
        bus.mem[kBar + 0x00] = 0x40u; // IC_CON SLAVE_DISABLE
        bus.mem[kBar + 0x04] = 0x1000u; // IC_TAR 10-bit initially set

        R8NvlI2cMasterConfig cfg;
        cfg.programPciBar0 = true;
        R8NvlI2cMaster i2c(bus, cfg);
        assert(i2c.initialize() == 0);

        // Verify PCI writes: BAR0 low/high, PMCSR=0x08, and safe Command RMW (0x0006, NOT orig_bar0!).
        assert(bus.pci[MockLowLevelBus::pciKey(0x80, 0x15, 2, 0x10)] == 0x0029b004u);
        assert(bus.pci[MockLowLevelBus::pciKey(0x80, 0x15, 2, 0x14)] == 0x00000200u);
        assert(bus.pci[MockLowLevelBus::pciKey(0x80, 0x15, 2, 0x84)] == 0x00000008u);
        assert(bus.pci[MockLowLevelBus::pciKey(0x80, 0x15, 2, 0x04)] == 0x00000006u);

        // Verify DW_apb_i2c config and ZERO writes to low physical addresses (0x0 + offset).
        assert(bus.mem[kBar + 0x00] == 0x65u); // 0x40 | 0x25
        assert((bus.mem[kBar + 0x04] & 0x1000u) == 0u);
        assert(bus.mem[kBar + 0x6c] == 0x01u);
        for (const auto &op : bus.memLog) {
            if (op.write) assert(op.phys >= kBar && op.phys < kBar + 0x1000);
        }

        // Replay mode witnesses PCI 0x04 bug writing orig_bar0 | 2.
        bus.pci[MockLowLevelBus::pciKey(0x80, 0x15, 2, 0x10)] = 0x12345004u;
        R8NvlI2cMasterConfig repCfg;
        repCfg.programPciBar0 = true;
        repCfg.mode = R8ExecutionMode::FaithfulElfReplay;
        R8NvlI2cMaster i2cRep(bus, repCfg);
        assert(i2cRep.programPciDevice() == 0);
        assert(bus.pci[MockLowLevelBus::pciKey(0x80, 0x15, 2, 0x04)] == 0x12345006u);
    }

    // 3b. busy() MST_ACTIVITY bug fix + 7-bit address shift + 11 clear regs + normal TX/RX.
    {
        MockLowLevelBus bus;
        bus.mem[kBar + 0x70] = 0x21u; // ACTIVITY | MST_ACTIVITY
        R8NvlI2cMaster i2cSafe(bus);
        bool busy = false;
        assert(i2cSafe.isBusy(busy) == 0 && busy == true); // Safe fixes MST_ACTIVITY!

        R8NvlI2cMasterConfig repCfg;
        repCfg.mode = R8ExecutionMode::FaithfulElfReplay;
        R8NvlI2cMaster i2cRep(bus, repCfg);
        assert(i2cRep.isBusy(busy) == 0 && busy == false); // Replay witnesses (0x21 & 0x21) != 1!

        // Full word read & write with resetController triggered (!TX_EMPTY initially).
        bus.memLog.clear();
        bus.mem[kBar + 0x6c] = 0x01u;
        bus.mem[kBar + 0x9c] = 0x00u;
        bus.memSeq[kBar + 0x34] = {0x00u, 0x10u, 0x10u, 0x10u}; // !TX_EMPTY -> reset -> TX_EMPTY
        bus.mem[kBar + 0x80] = 0x00u; // no abort
        // Status reads: isBusy(0), pre-TX drain(0), pre-RX[0] drain(0), RX[0] wait(RFNE=8),
        // pre-RX[1] drain(0), RX[1] wait(RFNE=8).
        bus.memSeq[kBar + 0x70] = {0x00u, 0x00u, 0x00u, 0x08u, 0x00u, 0x08u};
        bus.memSeq[kBar + 0x10] = {0x34u, 0x12u};

        std::uint16_t wordOut = 0;
        assert(i2cSafe.readWord(0x40, 0x99, wordOut) == 0);
        assert(wordOut == 0x1234u);
        assert((bus.mem[kBar + 0x04] & 0x3ffu) == 0x20u); // 0x40 >> 1 == 0x20

        // Verify exact 11 clear registers read in order.
        static const std::uint64_t kExpectedClear[11] = {
            0x40, 0x54, 0x44, 0x48, 0x4c, 0x50, 0x58, 0x5c, 0x60, 0x64, 0x68
        };
        std::size_t clearIdx = 0;
        std::vector<std::uint32_t> dataCmdWrites;
        for (const auto &op : bus.memLog) {
            if (!op.write && clearIdx < 11 && op.phys == kBar + kExpectedClear[clearIdx]) {
                ++clearIdx;
            }
            if (op.write && op.phys == kBar + 0x10) {
                dataCmdWrites.push_back(static_cast<std::uint32_t>(op.value));
            }
        }
        assert(clearIdx == 11);
        // TX[0]=0x99|RESTART(0x400), RX[0]=CMD(0x100)|RESTART(0x400), RX[1]=CMD(0x100)|STOP(0x200).
        assert(dataCmdWrites.size() == 3);
        assert(dataCmdWrites[0] == (0x99u | 0x400u));
        assert(dataCmdWrites[1] == (0x100u | 0x400u));
        assert(dataCmdWrites[2] == (0x100u | 0x200u));

        // Write-only word sets STOP on last TX byte.
        bus.memLog.clear();
        bus.memSeq.clear();
        bus.memSeqIdx.clear();
        bus.mem[kBar + 0x34] = 0x10u;
        bus.mem[kBar + 0x70] = 0x00u;
        bus.mem[kBar + 0x80] = 0x00u;
        assert(i2cSafe.writeWord(0x40, 0x21, 0xabcd) == 0);
        dataCmdWrites.clear();
        for (const auto &op : bus.memLog) {
            if (op.write && op.phys == kBar + 0x10) {
                dataCmdWrites.push_back(static_cast<std::uint32_t>(op.value));
            }
        }
        assert(dataCmdWrites.size() == 3);
        assert(dataCmdWrites[0] == (0x21u | 0x400u));
        assert(dataCmdWrites[1] == 0xcdu);
        assert(dataCmdWrites[2] == (0xabu | 0x200u));
    }

    // 3c. Negative paths: busy -EBUSY, drain/TX/RX -ETIMEDOUT, abort -EIO + zeroing, len > 512 guard.
    {
        MockLowLevelBus bus;
        R8NvlI2cMasterConfig cfg;
        cfg.maxBusyPolls = 4;
        cfg.maxDrainPolls = 4;
        cfg.maxTransferPolls = 4;
        R8NvlI2cMaster i2c(bus, cfg);

        // Busy stuck -> -EBUSY (never falls through!).
        bus.mem[kBar + 0x34] = 0x10u;
        bus.mem[kBar + 0x70] = 0x21u;
        std::uint8_t outByte = 0x99;
        assert(i2c.readByte(0x40, 0x00, outByte) == -EBUSY && outByte == 0);

        // Stale RX drain stuck (RFNE always 1) -> -ETIMEDOUT.
        bus.mem[kBar + 0x70] = 0x08u;
        assert(i2c.readByte(0x40, 0x00, outByte) == -ETIMEDOUT && outByte == 0);

        // TX_EMPTY stuck (after initial check) -> -ETIMEDOUT.
        bus.mem[kBar + 0x70] = 0x00u;
        bus.mem[kBar + 0x80] = 0x00u;
        bus.memSeq[kBar + 0x34] = {0x10u, 0x00u};
        assert(i2c.writeByte(0x40, 0x00, 0x01) == -ETIMEDOUT);

        // RX RFNE stuck -> -ETIMEDOUT & buffer zeroed.
        bus.memSeq.clear();
        bus.memSeqIdx.clear();
        bus.mem[kBar + 0x34] = 0x10u;
        bus.mem[kBar + 0x70] = 0x00u;
        std::uint8_t rxBuf[4] = {0xfe, 0xfe, 0xfe, 0xfe};
        const std::uint8_t cmd = 0x01;
        assert(i2c.readBlock(0x40, &cmd, 1, rxBuf, 4) == -ETIMEDOUT);
        assert(rxBuf[0] == 0 && rxBuf[3] == 0);

        // TX abort (7-bit addr NACK) -> -EIO & probeAddress == Miss; arb-lost -> BusError.
        bus.mem[kBar + 0x80] = 0x0001u; // 7B_ADDR_NOACK
        R8BusStatus diag;
        assert(i2c.probeAddress(0x40, &diag) == R8BusProbeStatus::Miss);
        assert(diag.error == -EIO && diag.rawStatus == 0x0001u);

        bus.mem[kBar + 0x80] = 0x1000u; // ARB_LOST
        assert(i2c.probeAddress(0x40, &diag) == R8BusProbeStatus::BusError);

        // RX len > 512 buffer overflow guard!
        std::vector<std::uint8_t> over(513, 0x55);
        assert(i2c.readBlock(0x40, &cmd, 1, over.data(), over.size()) == -EINVAL);
        assert(over[0] == 0 && over[512] == 0);
        assert(i2c.readBlock(0x40, &cmd, 1, over.data(), 0) == -EINVAL);
    }
}

// ===========================================================================
// Group 4: R8MbSmbTransport (8086:6e23 / 8086:7f23 MMIO & 0xefa0 Port I/O)
// ===========================================================================
void testMbSmbTransport() {
    // 4a. Controller discovery: NVL 8086:6e23, ARL 8086:7f23, fallback Port I/O 0xefa0.
    {
        MockLowLevelBus bus;
        R8MbSmbConfig cfg;
        bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x00)] = 0x6e238086u;
        bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x10)] = 0xfe004004u;
        bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x14)] = 0x00000002u;
        assert(R8MbSmbTransport::discover(bus, true, false, cfg) == 0);
        assert(cfg.accessMode == R8MbSmbAccessMode::Mmio);
        assert(cfg.pciDeviceId == 0x6e23u);
        assert(cfg.mmioBase == 0x00000002fe004000ULL);

        bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x00)] = 0x7f238086u;
        assert(R8MbSmbTransport::discover(bus, false, true, cfg) == 0);
        assert(cfg.accessMode == R8MbSmbAccessMode::Mmio);
        assert(cfg.pciDeviceId == 0x7f23u);

        assert(R8MbSmbTransport::discover(bus, false, false, cfg) == 0);
        assert(cfg.accessMode == R8MbSmbAccessMode::PortIo);
        assert(cfg.ioBase == 0xefa0u);

        // Unmapped PCI BAR (0xffffffffu in low or high dword) MUST fail with -ENODEV.
        bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x00)] = 0x6e238086u;
        bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x10)] = 0xffffffffu;
        bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x14)] = 0x00000000u;
        assert(R8MbSmbTransport::discover(bus, true, false, cfg) == -ENODEV);
        bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x10)] = 0xfe004004u;
        bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x14)] = 0xffffffffu;
        assert(R8MbSmbTransport::discover(bus, true, false, cfg) == -ENODEV);

        // R16: Dynamic BAR4/BAR0 discovery on !isNvl && !isArl (requires class 0x0c05 at +0x08!).
        MockLowLevelBus w790Bus;
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x00)] = 0x7aa38086u;
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x04)] = 0x00000003u; // ioEn | memEn
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x08)] = 0x0c050011u; // class 0x0c05
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x10)] = 0x00403004u;
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x14)] = 0x00002000u;
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x20)] = 0x00000781u; // BAR4 I/O = 0x0780
        assert(R8MbSmbTransport::discover(w790Bus, false, false, cfg) == 0);
        assert(cfg.accessMode == R8MbSmbAccessMode::PortIo);
        assert(cfg.ioBase == 0x0780u && cfg.pciDeviceId == 0x7aa3u);

        // BAR4 disabled via PCI CMD (ioEn=0, memEn=1) -> falls back to 64-bit BAR0 MMIO!
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x04)] = 0x00000002u;
        assert(R8MbSmbTransport::discover(w790Bus, false, false, cfg) == 0);
        assert(cfg.accessMode == R8MbSmbAccessMode::Mmio);
        assert(cfg.mmioBase == 0x0000200000403000ULL && cfg.pciDeviceId == 0x7aa3u);

        // Generic 8086:7f23/6e23 with class 0x0c05 prefers 64-bit BAR0 MMIO even when BAR4 is valid!
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x00)] = 0x7f238086u;
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x04)] = 0x00000003u;
        assert(R8MbSmbTransport::discover(w790Bus, false, false, cfg) == 0);
        assert(cfg.accessMode == R8MbSmbAccessMode::Mmio);
        assert(cfg.mmioBase == 0x0000200000403000ULL && cfg.pciDeviceId == 0x7f23u);

        // Non-0x0c05 PCI class -> strictly preserves Port I/O 0xefa0 fallback!
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x00)] = 0x7aa38086u;
        w790Bus.pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x08)] = 0x06000011u;
        assert(R8MbSmbTransport::discover(w790Bus, false, false, cfg) == 0);
        assert(cfg.accessMode == R8MbSmbAccessMode::PortIo);
        assert(cfg.ioBase == 0xefa0u && cfg.pciDeviceId == 0u);

        // ensureMbSmb(): zero ctor I/O, lazy BAR4 0x0780 discovery, config preservation, idempotency.
        auto sharedBus = std::make_shared<MockLowLevelBus>();
        sharedBus->pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x00)] = 0x7aa38086u;
        sharedBus->pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x04)] = 0x00000003u;
        sharedBus->pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x08)] = 0x0c050011u;
        sharedBus->pci[MockLowLevelBus::pciKey(0, 0x1f, 4, 0x20)] = 0x00000781u;
        R9LiveTransportConfig liveCfg;
        liveCfg.mbSmbConfig.maxBusyPolls = 13u;
        liveCfg.mbSmbConfig.busyPollDelayUs = 77u;
        liveCfg.mbSmbConfig.maxTransferPolls = 42u;
        liveCfg.mbSmbConfig.transferPollDelayUs = 19u;
        liveCfg.mbSmbConfig.maxRetries = 3u;
        liveCfg.mbSmbConfig.mode = R8ExecutionMode::FaithfulElfReplay;
        R9LiveTransportBundle lazySmb = makeR9LiveTransportBundleFromBus(sharedBus, liveCfg);
        assert(sharedBus->pciLog.empty() && !lazySmb.mbSmbDiscovered);
        assert(lazySmb.mbSmbConcrete->config().ioBase == 0xefa0u);
        int smbErr = 0;
        assert(ensureMbSmb(lazySmb, &smbErr) && smbErr == 0 && lazySmb.mbSmbDiscovered);
        assert(lazySmb.mbSmbConcrete->config().accessMode == R8MbSmbAccessMode::PortIo);
        assert(lazySmb.mbSmbConcrete->config().ioBase == 0x0780u);
        assert(lazySmb.mbSmbConcrete->config().maxBusyPolls == 13u);
        assert(lazySmb.mbSmbConcrete->config().busyPollDelayUs == 77u);
        assert(lazySmb.mbSmbConcrete->config().maxTransferPolls == 42u);
        assert(lazySmb.mbSmbConcrete->config().transferPollDelayUs == 19u);
        assert(lazySmb.mbSmbConcrete->config().maxRetries == 3u);
        assert(lazySmb.mbSmbConcrete->config().mode == R8ExecutionMode::FaithfulElfReplay);
        const std::size_t pciCountAfterFirst = sharedBus->pciLog.size();
        assert(pciCountAfterFirst > 0u);
        assert(ensureMbSmb(lazySmb, &smbErr) && smbErr == 0);
        assert(sharedBus->pciLog.size() == pciCountAfterFirst); // idempotent!
    }

    // 4b. 3-state probeAddress (Hit / Miss / BusError) -- never conflates timeout with Hit!
    {
        MockLowLevelBus bus;
        R8MbSmbConfig cfg;
        cfg.accessMode = R8MbSmbAccessMode::PortIo;
        cfg.ioBase = 0xefa0;
        cfg.maxBusyPolls = 3;
        R8MbSmbTransport smb(bus, cfg);
        R8BusStatus diag;

        // Clean Hit: idle (0x00) -> busy (0x01) -> INTR (0x02).
        bus.ioSeq[0xefa0] = {0x00u, 0x01u, 0x02u};
        bus.ioSeqIdx.clear();
        assert(smb.probeAddress(0x20, &diag) == R8BusProbeStatus::Hit);
        assert(diag.error == 0);
        // D00-03 regression: probeAddress() MUST write HST_STS=0xFF & AUXS=0x01 cleanup on Hit!
        assert(bus.io[0xefa0] == 0xffu);
        assert(bus.io[0xefac] == 0x01u);

        // Clean Miss (DEV_ERR=0x04) also runs cleanupController()!
        bus.io.clear();
        bus.ioSeq[0xefa0] = {0x00u, 0x04u};
        bus.ioSeqIdx.clear();
        assert(smb.probeAddress(0x20, &diag) == R8BusProbeStatus::Miss);
        assert(diag.error == -ENXIO);
        assert(bus.io[0xefa0] == 0xffu);
        assert(bus.io[0xefac] == 0x01u);

        // Timeout (HOST_BUSY stuck = 0x01): Safe returns BusError (-ETIMEDOUT), NOT Hit! Also cleans up!
        bus.io.clear();
        bus.ioSeq[0xefa0] = {0x00u, 0x01u, 0x01u, 0x01u};
        bus.ioSeqIdx.clear();
        assert(smb.probeAddress(0x20, &diag) == R8BusProbeStatus::BusError);
        assert(diag.error == -ETIMEDOUT);
        assert(bus.io[0xefa0] == 0xffu);

        // FaithfulElfReplay witnesses original valid_address misclassifying timeout (0x01) as Hit!
        R8MbSmbConfig repCfg = cfg;
        repCfg.mode = R8ExecutionMode::FaithfulElfReplay;
        R8MbSmbTransport smbRep(bus, repCfg);
        bus.ioSeq[0xefa0] = {0x00u, 0x01u, 0x01u, 0x01u};
        bus.ioSeqIdx.clear();
        assert(smbRep.probeAddress(0x20, &diag) == R8BusProbeStatus::Hit);

        // BUS_ERR (0x08) / FAILED (0x10) / pre-wait stuck -> BusError.
        bus.ioSeq[0xefa0] = {0x00u, 0x08u};
        bus.ioSeqIdx.clear();
        assert(smb.probeAddress(0x20, &diag) == R8BusProbeStatus::BusError && diag.error == -EIO);

        bus.ioSeq[0xefa0] = {0x01u, 0x01u, 0x01u};
        bus.ioSeqIdx.clear();
        assert(smb.probeAddress(0x20, &diag) == R8BusProbeStatus::BusError && diag.error == -EBUSY);

        // D00-03 regression: acquireController() polls transient HOST_BUSY -> succeeds once clear,
        // and readByte/writeByte retry on transient error when maxRetries > 1.
        {
            R8MbSmbConfig retryCfg = cfg;
            retryCfg.maxBusyPolls = 4;
            retryCfg.maxRetries = 2;
            R8MbSmbTransport smbRetry(bus, retryCfg);
            bus.io[0xefa5] = 0x7bu;
            // Attempt 1: busy -> idle -> DEV_ERR (0x04); Attempt 2: busy -> idle -> INTR (0x02)
            bus.ioSeq[0xefa0] = {0x01u, 0x00u, 0x04u, 0x01u, 0x00u, 0x02u};
            bus.ioSeqIdx.clear();
            std::uint8_t rdVal = 0;
            assert(smbRetry.readByte(0x20, 0x01, rdVal, &diag) == 0 && rdVal == 0x7bu);
            assert(bus.io[0xefa0] == 0xffu);
        }
    }

    // 4c. InternalI2CBlock (Port I/O: fixes missing HST_D0=len) & InternalI2CBlock2 (MMIO: fixes AUXC=0x03, base+off, timeout).
    {
        // Port I/O block write.
        MockLowLevelBus bus;
        R8MbSmbConfig cfg;
        cfg.accessMode = R8MbSmbAccessMode::PortIo;
        cfg.ioBase = 0xefa0;
        cfg.maxTransferPolls = 4;
        R8MbSmbTransport smbIo(bus, cfg);

        bus.ioSeq[0xefa0] = {0x00u, 0x02u}; // acquire idle -> start INTR
        const std::uint8_t cmd = 0x01;
        const std::uint8_t tx[4] = {0x10, 0x20, 0x30, 0x40};
        assert(smbIo.writeBlock(0x40, &cmd, 1, tx, 4) == 0);
        // Verify HST_D0 (0xefa5) == 4 and AUXC (0xefad) == 0x03!
        assert(bus.io[0xefa5] == 4u);
        assert(bus.io[0xefad] == 0x03u);
        assert(bus.io[0xefa0] == 0xffu); // cleanup HST_STS
        assert(bus.io[0xefac] == 0x01u); // cleanup AUXS

        // Port I/O Replay witnesses omission of HST_D0=len.
        bus.io.clear();
        bus.ioSeqIdx.clear();
        R8MbSmbConfig ioRepCfg = cfg;
        ioRepCfg.mode = R8ExecutionMode::FaithfulElfReplay;
        R8MbSmbTransport smbIoRep(bus, ioRepCfg);
        assert(smbIoRep.writeBlock(0x40, &cmd, 1, tx, 4) == 0);
        assert(bus.io.count(0xefa5) == 0u);

        // MMIO block write (InternalI2CBlock2).
        const std::uint64_t kMmio = 0x00000002fe004000ULL;
        R8MbSmbConfig mmioCfg;
        mmioCfg.accessMode = R8MbSmbAccessMode::Mmio;
        mmioCfg.mmioBase = kMmio;
        mmioCfg.maxTransferPolls = 4;
        R8MbSmbTransport smbMmio(bus, mmioCfg);

        bus.memLog.clear();
        bus.memSeq[kMmio + 0x00] = {0x00u, 0x02u};
        assert(smbMmio.writeBlock(0x40, &cmd, 1, tx, 4) == 0);
        assert(bus.mem[kMmio + 0x0d] == 0x03u); // AUXC = 0x03 fixed!
        assert(bus.mem[kMmio + 0x05] == 4u);    // HST_D0 = 4 fixed!
        for (const auto &op : bus.memLog) {
            if (op.write) assert(op.phys >= kMmio && op.phys < kMmio + 0x100); // zero writes to 0x0+off!
        }

        // MMIO Replay witnesses omission of AUXC=0x03 and HST_D0=len.
        bus.mem.clear();
        bus.memSeqIdx.clear();
        R8MbSmbConfig mmioRepCfg = mmioCfg;
        mmioRepCfg.mode = R8ExecutionMode::FaithfulElfReplay;
        R8MbSmbTransport smbMmioRep(bus, mmioRepCfg);
        assert(smbMmioRep.writeBlock(0x40, &cmd, 1, tx, 4) == 0);
        assert(bus.mem.count(kMmio + 0x0d) == 0u);
        assert(bus.mem.count(kMmio + 0x05) == 0u);

        // Bounded InternalSmBusStart2 timeout (never infinite spin!).
        bus.memSeq[kMmio + 0x00] = {0x00u, 0x01u, 0x01u, 0x01u, 0x01u};
        bus.memSeqIdx.clear();
        assert(smbMmio.writeBlock(0x40, &cmd, 1, tx, 4) == -ETIMEDOUT);

        // Truncated & oversized readBlock + length bounds (> 32 rejected).
        std::uint8_t rx[4] = {0xaa, 0xaa, 0xaa, 0xaa};
        bus.memSeq[kMmio + 0x00] = {0x00u, 0x02u};
        bus.memSeqIdx.clear();
        bus.memSeq[kMmio + 0x05] = {2u}; // truncated (expected 4, got 2)
        assert(smbMmio.readBlock(0x40, &cmd, 1, rx, 4) == -EIO);
        assert(rx[0] == 0 && rx[3] == 0);

        bus.memSeqIdx.clear();
        bus.memSeq[kMmio + 0x05] = {8u}; // oversized (> caller buffer 4)
        assert(smbMmio.readBlock(0x40, &cmd, 1, rx, 4) == -EMSGSIZE);

        std::uint8_t big[33] = {};
        assert(smbMmio.writeBlock(0x40, &cmd, 1, big, 33) == -EINVAL);
        assert(smbMmio.readBlock(0x40, &cmd, 1, big, 33) == -EINVAL);
    }
}

// ===========================================================================
// Group 5: VRM Controllers (checkVrm, Factory, vrm2308, vrm3701, vrm2825, vrm2901, vrm1356)
// ===========================================================================
void testCheckVrmAndFactory() {
    MockVrmEnv env;

    // Strix Halo "Pro WS" + 0x42 Hit -> 0x18 (vrm2825), balanced stopec/startec.
    env.probeMap[0x42] = R8BusProbeStatus::Hit;
    R8VrmProbeContext shPro;
    shPro.isStrixHalo = true;
    shPro.motherboardProduct = "Pro WS TRX-STX Demo";
    R8VrmCheckResult r = checkVrm(env, env, shPro);
    assert(r.error == 0 && r.vrmCode == 0x18 && r.typeId == R8VrmFactory::TypeVrm2825);
    assert(r.family == R8VrmFamily::Vrm2825 && env.stopDepth == 0 && env.stopWrites == env.startWrites);

    // Non-"Pro WS" Strix Halo returns 0 immediately without touching bus.
    const unsigned prevStops = env.stopWrites;
    R8VrmProbeContext shOther;
    shOther.isStrixHalo = true;
    shOther.motherboardProduct = "ROG STRIX Demo";
    r = checkVrm(env, env, shOther);
    assert(r.error == 0 && r.vrmCode == 0 && env.stopWrites == prevStops);

    // D00-02 regression: MANGO / VZEDC exclusion returns 0 immediately without touching bus.
    {
        const unsigned stopsBefore = env.stopWrites;
        R8VrmProbeContext mangoCtx;
        mangoCtx.isNvl = true;
        mangoCtx.motherboardProduct = "ASUS MANGO BOARD";
        r = checkVrm(env, env, mangoCtx);
        assert(r.error == 0 && r.vrmCode == 0 && env.stopWrites == stopsBefore);

        R8VrmProbeContext vzedcCtx;
        vzedcCtx.isNvl = true;
        vzedcCtx.motherboardProduct = "ROG MAXIMUS Z990 VZEDC";
        r = checkVrm(env, env, vzedcCtx);
        assert(r.error == 0 && r.vrmCode == 0 && env.stopWrites == stopsBefore);
    }

    // D00-02 regression: Strix Halo "Pro WS" 0x42 Miss falls through to legacy probes (e.g. 0x80 -> 0x09).
    {
        MockVrmEnv envFall;
        envFall.probeMap[0x42] = R8BusProbeStatus::Miss;
        envFall.probeMap[0x80] = R8BusProbeStatus::Hit;
        r = checkVrm(envFall, envFall, shPro);
        assert(r.error == 0 && r.vrmCode == 0x09u && envFall.stopDepth == 0);
    }

    // D00-02 regression: GNR-SP (0x14), ARL Z890 (0x13), W790 (0x0f), and legacy EC-SMB (0x0a).
    {
        MockVrmEnv envPlat;
        R8VrmProbeContext gnrCtx;
        gnrCtx.isGnrSp = true;
        envPlat.probeMap[0xa0] = R8BusProbeStatus::Hit;
        r = checkVrm(envPlat, envPlat, gnrCtx);
        assert(r.error == 0 && r.vrmCode == 0x14u && envPlat.stopDepth == 0);

        MockVrmEnv envArl;
        R8VrmProbeContext arlCtx;
        arlCtx.motherboardProduct = "ROG MAXIMUS Z890 APEX";
        envArl.probeMap[0x40] = R8BusProbeStatus::Hit;
        envArl.setReg32(0x40, 0, 0xad, 0x00009700u); // adBuf[1] in [0x96, 0x99] -> 0x13
        r = checkVrm(envArl, envArl, arlCtx);
        assert(r.error == 0 && r.vrmCode == 0x13u && envArl.stopDepth == 0);

        MockVrmEnv envW790;
        R8VrmProbeContext w790Ctx;
        w790Ctx.motherboardProduct = "Pro WS W790E-SAGE SE";
        envW790.probeMap[0xbe] = R8BusProbeStatus::Hit;
        envW790.setReg32(0xbe, 0, 0xad, 0x0000008cu); // legacy mock adBuf[0] == 0x8c -> 0x0f
        r = checkVrm(envW790, envW790, w790Ctx);
        assert(r.error == 0 && r.vrmCode == 0x0fu &&
               r.typeId == R8VrmFactory::TypeVrm152c &&
               r.family == R8VrmFamily::Vrm152c &&
               envW790.stopDepth == 0);

        // R16: Live W790 SMBus Block count-prefixed [0x03, 0x8c] via opcode 0x0b (NOT 0x31!),
        // plus negative rejection of invalid count prefix [0xff, 0x8c].
        {
            MockLowLevelBus ecBus;
            ecBus.ecMode = true;
            // Mailbox status script: probe 0x40 -> NACK (0x81), probe 0xbe -> Hit (0x80),
            // writeByte 0x00=0 -> OK (0x80), readSmbusBlock 0xad (opcode 0x0b) -> OK (0x80).
            ecBus.ecMailboxStatusScript = {0x81u, 0x80u, 0x80u, 0x80u};
            // Populated by EC firmware upon opcode 0x0b (Rd_ECSMB_Block) launch so preceding
            // writeByte(0xbe, 0x00, 0x00) writing 0x00 to EC[0,0x04] does not clobber it.
            ecBus.ecSmbBlockReadResponse = {0x03u, 0x8cu};
            R8EcPortTransport ecPort(ecBus);
            R8EcSmbusTransport ecSmb(ecPort);
            R8VrmProbeContext liveW790;
            liveW790.isNvl = false;
            liveW790.motherboardProduct = "Pro WS W790-ACE";
            const R8VrmCheckResult w790Live = checkVrm(ecPort, ecSmb, liveW790);
            assert(w790Live.error == 0 && w790Live.vrmCode == 0x0fu &&
                   w790Live.typeId == R8VrmFactory::TypeVrm152c &&
                   w790Live.family == R8VrmFamily::Vrm152c &&
                   ecPort.stopDepth() == 0u);
            // Verify opcode 0x0b (Rd_ECSMB_Block) was issued and opcode 0x31 was NOT!
            bool saw0b = false;
            bool saw31 = false;
            for (const auto &w : ecBus.ecRamWrites) {
                if (w.first == MockLowLevelBus::ecKey(0u, 0x00u)) {
                    if (w.second == 0x0bu) saw0b = true;
                    if (w.second == 0x31u) saw31 = true;
                }
            }
            assert(saw0b && !saw31);

            // Negative case: invalid count prefix [0xff, 0x8c] MUST NOT match 0x0f!
            MockVrmEnv envBadW790;
            envBadW790.probeMap[0xbe] = R8BusProbeStatus::Hit;
            envBadW790.setReg32(0xbe, 0, 0xad, 0x00008cffu);
            const R8VrmCheckResult badRes = checkVrm(envBadW790, envBadW790, w790Ctx);
            assert(badRes.error == 0 && badRes.vrmCode == 0u && badRes.typeId == 0u);
        }

        MockVrmEnv envLeg;
        R8VrmProbeContext legCtx;
        legCtx.motherboardProduct = "GENERIC BOARD";
        envLeg.probeMap[0xb4] = R8BusProbeStatus::Hit;
        r = checkVrm(envLeg, envLeg, legCtx);
        assert(r.error == 0 && r.vrmCode == 0x0au && envLeg.stopDepth == 0);

        MockVrmEnv env0e;
        env0e.probeMap[0x86] = R8BusProbeStatus::Hit;
        env0e.setReg32(0x86, 0, 0x99, 0x00000002u);
        r = checkVrm(env0e, env0e, legCtx);
        assert(r.error == 0 && r.vrmCode == 0x0eu &&
               r.typeId == R8VrmFactory::TypeVrm2206 &&
               r.family == R8VrmFamily::Vrm2206 &&
               env0e.stopDepth == 0);

        MockVrmEnv env0d;
        env0d.probeMap[0xc2] = R8BusProbeStatus::Hit;
        env0d.setReg32(0xc2, 0, 0xad, 0x49d28a00u);
        r = checkVrm(env0d, env0d, legCtx);
        assert(r.error == 0 && r.vrmCode == 0x0du && env0d.stopDepth == 0);

        MockVrmEnv env0b;
        env0b.probeMap[0xc0] = R8BusProbeStatus::Hit;
        r = checkVrm(env0b, env0b, legCtx);
        assert(r.error == 0 && r.vrmCode == 0x0bu && env0b.stopDepth == 0);
    }

    // D-10 regression: HardwareService::readEcBank / writeEcBank default (-EOPNOTSUPP) & custom backend.
    {
        class DefaultEcBankBackend final : public HardwareBackend {
        public:
            Reply execute(const Request &) override { Reply r; r.error = -EOPNOTSUPP; return r; }
            CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { return CpuIdReply(); }
            Backend backend(Space) const override { return Backend::Unavailable; }
        };
        class CustomEcBankBackend final : public HardwareBackend {
        public:
            std::map<std::uint16_t, std::uint8_t> bankMem;
            Reply execute(const Request &) override { Reply r; r.error = -EOPNOTSUPP; return r; }
            CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { return CpuIdReply(); }
            Backend backend(Space) const override { return Backend::Module; }
            Reply readEcBank(std::uint8_t bank, std::uint8_t reg) override {
                Reply r;
                const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | reg);
                r.value = bankMem.count(k) ? bankMem[k] : 0u;
                return r;
            }
            Reply writeEcBank(std::uint8_t bank, std::uint8_t reg, std::uint8_t value) override {
                Reply r;
                const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | reg);
                bankMem[k] = value;
                return r;
            }
        };

        HardwareService defSvc(std::unique_ptr<HardwareBackend>(new DefaultEcBankBackend()));
        const Reply defRd = defSvc.readEcBank(2u, 0x0bu);
        assert(defRd.error == -EOPNOTSUPP && defRd.value == 0u);
        assert(defSvc.writeEcBank(2u, 0x0bu, 0x42u).error == -EOPNOTSUPP);

        HardwareService custSvc(std::unique_ptr<HardwareBackend>(new CustomEcBankBackend()));
        assert(custSvc.writeEcBank(2u, 0x0bu, 0x5cu).error == 0);
        const Reply custRd = custSvc.readEcBank(2u, 0x0bu);
        assert(custRd.error == 0 && custRd.value == 0x5cu);
    }

    // Strix Halo BusError fails closed.
    env.probeMap[0x42] = R8BusProbeStatus::BusError;
    r = checkVrm(env, env, shPro);
    assert(r.error != 0 && r.vrmCode == 0 && r.probeStatus == R8BusProbeStatus::BusError);
    assert(env.stopDepth == 0);

    // NVL 0x40 MFR_ID dispatch: 0x5254 / 0x5452 / 0x5202 -> 0x17 (vrm3701); 0x2502 -> 0x16; else -> 0x15.
    R8VrmProbeContext nvl;
    nvl.isNvl = true;
    env.probeMap[0x40] = R8BusProbeStatus::Hit;
    const std::uint16_t rtIds[3] = {0x5254u, 0x5452u, 0x5202u};
    for (int i = 0; i < 3; ++i) {
        env.setReg16(0x40, 0, 0x99, rtIds[i]);
        r = checkVrm(env, env, nvl);
        assert(r.error == 0 && r.vrmCode == 0x17 && r.typeId == R8VrmFactory::TypeVrm3701Ec);
        assert(r.family == R8VrmFamily::Vrm3701 && env.stopDepth == 0);
    }
    // EC-only nvl_mb3(0) P6 path (nvlI2c == nullptr): createByTypeId(chk.typeId) MUST succeed with Ec bus mode!
    {
        R8VrmFactoryDeps ecOnlyDeps;
        ecOnlyDeps.ec = &env;
        ecOnlyDeps.ecSmbus = &env;
        ecOnlyDeps.nvlI2c = nullptr;
        auto ecVrmByType = R8VrmFactory::createByTypeId(r.typeId, ecOnlyDeps);
        assert(ecVrmByType && ecVrmByType->family() == R8VrmFamily::Vrm3701);
        const auto *ec3701 = dynamic_cast<const R8Vrm3701 *>(ecVrmByType.get());
        assert(ec3701 != nullptr && ec3701->busMode() == R8Vrm2308BusMode::Ec);
        auto ecVrmByCode = R8VrmFactory::createByVrmCode(r.vrmCode, ecOnlyDeps);
        assert(ecVrmByCode && ecVrmByCode->family() == R8VrmFamily::Vrm3701);
    }
    env.setReg16(0x40, 0, 0x99, 0x2502u);
    r = checkVrm(env, env, nvl);
    assert(r.error == 0 && r.vrmCode == 0x16 && r.typeId == R8VrmFactory::TypeVrm2902);

    env.setReg16(0x40, 0, 0x99, 0x1234u);
    r = checkVrm(env, env, nvl);
    assert(r.error == 0 && r.vrmCode == 0x15 && r.family == R8VrmFamily::Vrm1356);

    // Factory creation across all R8 type IDs.
    R8VrmFactoryDeps deps;
    deps.ec = &env;
    deps.ecSmbus = &env;
    deps.nvlI2c = &env;
    deps.isStrixHalo = true;

    auto c3701Nvl = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm3701NvlI2c, deps);
    assert(c3701Nvl && c3701Nvl->family() == R8VrmFamily::Vrm3701 && c3701Nvl->address() == 0x40);
    auto c3701Ec = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm3701Ec, deps);
    assert(c3701Ec && c3701Ec->family() == R8VrmFamily::Vrm3701);
    auto c2825 = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm2825, deps);
    assert(c2825 && c2825->family() == R8VrmFamily::Vrm2825 && c2825->address() == 0x42);
    auto c2901 = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm2901, deps);
    assert(c2901 && c2901->family() == R8VrmFamily::Vrm2901 && c2901->address() == 0x48);
    auto c2308 = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm2308, deps);
    assert(c2308 && c2308->family() == R8VrmFamily::Vrm2308 && c2308->address() == 0x80);
    auto c1356 = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm1356, deps);
    assert(c1356 && c1356->family() == R8VrmFamily::Vrm1356 && c1356->address() == 0x40);
    auto c2206 = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm2206, deps);
    assert(c2206 && c2206->family() == R8VrmFamily::Vrm2206 && c2206->address() == 0x86);
    auto c2206ByCode = R8VrmFactory::createByVrmCode(0x0eu, deps);
    assert(c2206ByCode && c2206ByCode->family() == R8VrmFamily::Vrm2206 && c2206ByCode->address() == 0x86);
    auto c152c = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm152c, deps);
    assert(c152c && c152c->family() == R8VrmFamily::Vrm152c && c152c->address() == 0xbe);
    auto c152cByCode = R8VrmFactory::createByVrmCode(0x0fu, deps);
    assert(c152cByCode && c152cByCode->family() == R8VrmFamily::Vrm152c && c152cByCode->address() == 0xbe);
    auto c1528 = R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm1528, deps);
    assert(c1528 && c1528->family() == R8VrmFamily::Vrm1528 && c1528->address() == 0xbc);
    auto c1528ByCode = R8VrmFactory::createByVrmCode(0x10u, deps);
    assert(c1528ByCode && c1528ByCode->family() == R8VrmFamily::Vrm1528 && c1528ByCode->address() == 0xbc);
    assert(!R8VrmFactory::createByTypeId(0x9999u, deps));
}

void testVrm2308AndVrm3701() {
    // 5a. vrm2308 calibration table, mode 3 skip, rd32/wr32, dis_ocp1/2, wr_vcore2(0) page 4.
    {
        MockVrmEnv env;
        const double kExpected[8] = {255.75, 15.984375, 31.96875, 63.9375, 127.875, 255.75, 511.5, 1023.0};
        for (int i = 0; i < 8; ++i) {
            env.setReg8(0x80, 0, 0x24, static_cast<std::uint8_t>(i));
            R8Vrm2308 vrm(R8Vrm2308BusMode::Ec, &env, &env);
            assert(vrm.initialize() == 0);
            assert(approxEqual(vrm.currentScale1(), kExpected[i]));
            assert(approxEqual(vrm.currentScale2(), 63.9375));
            assert(env.stopDepth == 0);
        }

        // bus_mode == 3 (NvlI2c) skips 0xef/0x24/0x64 init completely.
        env.trace.clear();
        R8Vrm2308 vrmNvl(R8Vrm2308BusMode::NvlI2c, &env, &env);
        assert(vrmNvl.initialize() == 0 && env.trace.empty());

        // rd32/wr32 round-trip, dis_ocp1/dis_ocp2, and wr_vcore2(0) page 4 fix.
        assert(vrmNvl.writeDword(0x01, 0x00024c3cu).error == 0);
        const auto rd32Res = vrmNvl.readDword(0x01);
        assert(rd32Res.error == 0 && rd32Res.rawValue == 0x00024c3cu);

        assert(vrmNvl.disableOcp(1).error == 0);
        assert(env.getReg8(0x80, 2, 0x57) == 0xbf);
        assert(vrmNvl.disableOcp(2).error == 0);
        assert(env.getReg8(0x80, 2, 0x97) == 0xeb);
        assert(vrmNvl.disableOcp(3).error == -EINVAL);

        assert(vrmNvl.disableVcore2Override().error == 0);
        assert(env.currentPage[0x80] == 4); // fixed from page 3 -> page 4!
    }

    // 5b. vrm3701 SafeHardwareWrite: ALL 6 original bugs fixed + atomic nested arbitration!
    {
        MockVrmEnv env;
        env.refCountedArbitration = true;
        R8Vrm3701 vrm(R8Vrm2308BusMode::Ec, &env, &env, 0x40, R8ExecutionMode::SafeHardwareWrite);
        assert(vrm.initialize() == 0 && env.stopDepth == 0);

        // Bug 1 fix: wr_vcore2 writes loop 1 (NOT loop 0!) under ONE continuous EC arbitration envelope.
        env.ecStoppedAtOp.clear();
        env.stopWrites = 0;
        env.startWrites = 0;
        assert(vrm.writeVcore(1, 1100).error == 0);
        assert(env.stopWrites == 1 && env.startWrites == 1); // continuous across writeOffset + 0x21/0xcf!
        assert(vrm.writeVcore(2, 950).error == 0);
        assert(env.stopWrites == 2 && env.startWrites == 2);
        assert(vrm.writeVcore(3, 1250).error == 0);
        assert(env.stopWrites == 3 && env.startWrites == 3);
        // Every single bus op during writeVcore must execute with EC stopped!
        for (bool stopped : env.ecStoppedAtOp) assert(stopped);
        assert(env.stopDepth == 0 && env.stopWrites == env.startWrites);

        const auto rv1 = vrm.readVcore(1);
        const auto rv2 = vrm.readVcore(2);
        const auto rv3 = vrm.readVcore(3);
        assert(rv1.error == 0 && approxEqual(rv1.scaledValue, 1100.0));
        assert(rv2.error == 0 && approxEqual(rv2.scaledValue, 950.0));
        assert(rv3.error == 0 && approxEqual(rv3.scaledValue, 1250.0));
        // Invalid voltage < 245 rejected cleanly.
        assert(vrm.writeVcore(1, 100).error == -EINVAL);

        // Bug 2 fix: wrv(loop, 0) clears bit 11 override so readVcore returns 0!
        assert(vrm.writeVcore(1, 0).error == 0);
        assert((env.getReg16(0x40, 0, 0xcf) & 0x0800u) == 0u);
        assert(approxEqual(vrm.readVcore(1).scaledValue, 0.0));

        // Bug 3 fix: rdoff sign-extends int8_t BEFORE *5 (handles -200 mV cleanly) AND releases startEc on override!
        assert(vrm.writeOffset(1, -200).error == 0);
        const auto ro1 = vrm.readOffset(1);
        assert(ro1.error == 0 && approxEqual(ro1.scaledValue, -200.0));
        assert(vrm.writeOffset(1, 300).error == 0);
        assert(approxEqual(vrm.readOffset(1).scaledValue, 300.0));
        // Override active on rail 2 -> readOffset returns 0 with balanced EC guard!
        assert(vrm.readOffset(2).error == 0 && approxEqual(vrm.readOffset(2).scaledValue, 0.0));
        assert(env.stopDepth == 0);

        // Bug 4 fix: PMBus LINEAR11 signed 5-bit exponent (u=29 -> exp=-3, m=200 -> 25.0 A).
        env.setReg16(0x40, 0, 0x8c, static_cast<std::uint16_t>((29u << 11) | 200u));
        const auto i1 = vrm.getIout(1);
        assert(i1.error == 0 && approxEqual(i1.scaledValue, 25.0));
        // Negative mantissa (-100) with exp=-2 (u=30) -> -25.0 A.
        const std::uint16_t negM = static_cast<std::uint16_t>((-100) & 0x07ff);
        assert(approxEqual(r8DecodeLinear11(static_cast<std::uint16_t>((30u << 11) | negM)), -25.0));
        // Positive exponent (+2, m=10 -> 40.0 A).
        assert(approxEqual(r8DecodeLinear11(static_cast<std::uint16_t>((2u << 11) | 10u)), 40.0));

        // Bug 5 fix: wr_ll & wr_ll3 lower-bound clamp (level <= 0 -> level 1, > 7 -> level 7) + full 1..7 round-trip.
        assert(vrm.writeLoadline(1, 0).error == 0);
        assert(env.getReg16(0x40, 0x51, 0x02) == 0xaa && env.getReg32(0x40, 0x51, 0x01) == 0x24c3cu);
        assert(vrm.writeLoadline(3, -5).error == 0);
        assert(env.getReg16(0x40, 0x55, 0x02) == 0x136 && env.getReg32(0x40, 0x55, 0x01) == 0x14295u);
        assert(vrm.writeLoadline(1, 99).error == 0 && env.getReg16(0x40, 0x51, 0x02) == 0x18);
        for (int lvl = 1; lvl <= 7; ++lvl) {
            assert(vrm.writeLoadline(1, lvl).error == 0);
            assert(approxEqual(vrm.readLoadline(1).scaledValue, static_cast<double>(lvl)));
            assert(vrm.writeLoadline(3, lvl).error == 0);
            assert(approxEqual(vrm.readLoadline(3).scaledValue, static_cast<double>(lvl)));
        }
        assert(approxEqual(vrm.readLoadline(2).scaledValue, 1.0));
        assert(vrm.writeLoadline(2, 4).error == 0);

        // Bug 6 fix: VRM_PARENT::dis_ocp on vrm3701 rejects wrong-class vrm2308::dis_ocp1!
        env.trace.clear();
        assert(vrm.disableOcp(0).error == -ENOTSUP && env.trace.empty());

        // OCP 1..3 + negative clamp + all telemetry channels.
        assert(vrm.writeOcp(1, -50.0).error == 0 && env.getReg8(0x40, 0x52, 0x64) == 0);
        assert(vrm.writeOcp(2, 400.0).error == 0 && approxEqual(vrm.readOcp(2).scaledValue, 400.0));
        env.setReg16(0x40, 0, 0x8b, 200u); // 200*5+245 = 1245 mV
        env.setReg16(0x40, 0, 0x96, 300u); // 150 W
        env.setReg16(0x40, 0, 0x8d, 58u);  // 58 C
        env.setReg16(0x40, 0, 0x88, 375u); // 12000 mV
        env.setReg16(0x40, 0, 0x89, 15u);  // 15 A
        env.setReg16(0x40, 0, 0x97, 320u); // 160 W
        assert(approxEqual(vrm.getVout(1).scaledValue, 1245.0));
        assert(approxEqual(vrm.getPout(1).scaledValue, 150.0));
        assert(approxEqual(vrm.getTemp(1).scaledValue, 58.0));
        assert(approxEqual(vrm.getVin(1).scaledValue, 12000.0));
        assert(approxEqual(vrm.getIin(1).scaledValue, 15.0));
        assert(approxEqual(vrm.getPin(1).scaledValue, 160.0));

        // Resume error propagation when startEc fails.
        env.failStartEc = -EIO;
        const auto failRes = vrm.readOcp(1);
        assert(failRes.resumeError == -EIO && failRes.error == -EIO);
        env.failStartEc = 0;
    }

    // 5c. vrm3701 FaithfulElfReplay witnesses ALL 6 original bugs cleanly!
    {
        MockVrmEnv env;
        env.refCountedArbitration = false;
        R8Vrm3701 vrmRep(R8Vrm2308BusMode::Ec, &env, &env, 0x40, R8ExecutionMode::FaithfulElfReplay);

        // Witness 1: wr_vcore2 aliases loop 0!
        assert(vrmRep.writeVcore(2, 1000).error == 0);
        assert(env.getReg16(0x40, 0, 0x21) == static_cast<std::uint16_t>((1000 - 245) / 5));
        assert(env.getReg16(0x40, 1, 0x21) == 0u);

        // Witness 2: wrv(loop, 0) STILL sets bit 11 override!
        assert(vrmRep.writeVcore(1, 0).error == 0);
        assert((env.getReg16(0x40, 0, 0xcf) & 0x0800u) != 0u);

        // Witness 3: rdoff skips startec() when override active, and wraps -200 mV!
        const unsigned stopsBefore = env.stopWrites;
        const unsigned startsBefore = env.startWrites;
        assert(approxEqual(vrmRep.readOffset(1).scaledValue, 0.0));
        assert((env.stopWrites - stopsBefore) == (env.startWrites - startsBefore) + 1u); // leaked!
        env.stopDepth = 0;
        assert(vrmRep.writeOffset(1, -200).error == 0);
        // (0xd8 * 5) & 0xff == 0x38 == +56 instead of -200!
        assert(approxEqual(vrmRep.readOffset(1).scaledValue, 56.0));

        // Witness 4: LINEAR11 -u bug truncates u=29, m=200 to 0.0 A!
        env.setReg16(0x40, 0, 0x8c, static_cast<std::uint16_t>((29u << 11) | 200u));
        assert(approxEqual(vrmRep.getIout(1).scaledValue, 0.0));

        // Witness 5: wr_ll(0) safely traps underflow with -ERANGE instead of UB!
        assert(vrmRep.writeLoadline(1, 0).error == -ERANGE);

        // Witness 6: dis_ocp jumps to vrm2308::dis_ocp1 (0xef=2, 0x57=0xbf)!
        assert(vrmRep.disableOcp(0).error == 0);
        assert(env.getReg8(0x40, 2, 0x57) == 0xbf);
    }
}

void testVrm2825Vrm2901AndVrm1356() {
    // 5d. vrm2825 SafeHardwareWrite vs FaithfulElfReplay.
    {
        MockVrmEnv env;
        // 0x78: bits[2:0]=4 -> iScale1=0.25, bits[7:5]=5 -> iScale2=0.5.
        env.setReg16(0x42, 0, 0x78, static_cast<std::uint16_t>(4u | (5u << 5)));
        R8Vrm2825 vrm(static_cast<R8SmbusI2cTransport *>(&env), &env, 0x42,
                      R8ExecutionMode::SafeHardwareWrite);
        assert(vrm.initialize() == 0);
        assert(approxEqual(vrm.currentScale1(), 0.25));
        assert(approxEqual(vrm.currentScale2(), 0.5));
        assert(env.stopDepth == 0);

        // Vcore 1..3 + mv <= 4 disable override.
        assert(vrm.writeVcore(1, 1200).error == 0);
        assert(approxEqual(vrm.readVcore(1).scaledValue, 1200.0));
        assert(vrm.writeVcore(1, 0).error == 0);
        assert(approxEqual(vrm.readVcore(1).scaledValue, 0.0));
        assert(vrm.writeVcore(1, -5).error == -EINVAL);

        // Rail-2 current scale fix (get_i2 uses iScale2 = 0.5 in Safe mode, iScale1 = 0.25 in Replay).
        env.setReg16(0x42, 0, 0xa9, 100u);
        env.setReg16(0x42, 1, 0xa9, 100u);
        env.setReg16(0x42, 1, 0xa8, 200u); // 1000 mV
        assert(approxEqual(vrm.getIout(1).scaledValue, 25.0));
        assert(approxEqual(vrm.getIout(2).scaledValue, 50.0));
        assert(approxEqual(vrm.getPout(2).scaledValue, 50.0)); // 50A * 1000mV / 1000

        // Rail-2 Loadline table fix: ALL levels 1..8 round-trip cleanly on BOTH rail 1 & rail 2!
        for (int lvl = 1; lvl <= 8; ++lvl) {
            assert(vrm.writeLoadline(1, lvl).error == 0);
            assert(approxEqual(vrm.readLoadline(1).scaledValue, static_cast<double>(lvl)));
            assert(vrm.writeLoadline(2, lvl).error == 0);
            assert(approxEqual(vrm.readLoadline(2).scaledValue, static_cast<double>(lvl)));
        }

        // 10-bit signed offset fix: -1500 mV (step -300 -> 0x2d4, bits[9:8]==10b) round-trips!
        assert(vrm.writeOffset(1, -1500).error == 0);
        assert(approxEqual(vrm.readOffset(1).scaledValue, -1500.0));
        assert(vrm.writeOffset(2, 1500).error == 0);
        assert(approxEqual(vrm.readOffset(2).scaledValue, 1500.0));

        // OCP 1/2/3 rail-specific scaling + disableOcp(0) -> wr_ocp1(512.0).
        assert(vrm.writeOcp(1, 200.0).error == 0 && approxEqual(vrm.readOcp(1).scaledValue, 200.0));
        assert(vrm.writeOcp(2, 150.0).error == 0 && approxEqual(vrm.readOcp(2).scaledValue, 150.0));
        assert(vrm.writeOcp(3, 60.0).error == 0 && approxEqual(vrm.readOcp(3).scaledValue, 60.0));
        assert(vrm.writeOcp(1, -10.0).error == 0 && approxEqual(vrm.readOcp(1).scaledValue, 0.0));
        assert(vrm.disableOcp(0).error == 0 && approxEqual(vrm.readOcp(1).scaledValue, 510.0)); // 255*2

        // Vmin/Vmax & telemetry.
        assert(vrm.writeVmin(600).error == 0 && approxEqual(vrm.readVmin().scaledValue, 600.0));
        assert(vrm.writeVmax(1800).error == 0 && approxEqual(vrm.readVmax().scaledValue, 1800.0));
        env.setReg16(0x42, 0, 0xaa, 62u);
        env.setReg16(0x42, 0, 0xa7, 384u); // 384 * 31.25 = 12000 mV
        assert(approxEqual(vrm.getTemp(1).scaledValue, 62.0));
        assert(approxEqual(vrm.getVin(1).scaledValue, 12000.0));
        assert(approxEqual(vrm.getVin(3).scaledValue, 12000.0));
        assert(approxEqual(vrm.getIin(1).scaledValue, 0.0));
        assert(approxEqual(vrm.getPin(1).scaledValue, 0.0));

        // FaithfulElfReplay witnesses all 3 vrm2825 bugs:
        R8Vrm2825 vrmRep(static_cast<R8SmbusI2cTransport *>(&env), &env, 0x42,
                         R8ExecutionMode::FaithfulElfReplay);
        assert(vrmRep.initialize() == 0);
        assert(approxEqual(vrmRep.getIout(2).scaledValue, 25.0)); // ignores iScale2!
        assert(vrmRep.writeLoadline(2, 1).error == 0);
        assert(approxEqual(vrmRep.readLoadline(2).scaledValue, 5.0)); // CSWTCH.1043 0x2c reads back as level 5!
        assert(vrmRep.writeOffset(1, -1500).error == 0);
        assert(approxEqual(vrmRep.readOffset(1).scaledValue, 1060.0)); // 0xd4 * 5 misdecoded positive!
    }

    // 5e. vrm2901 Strix Halo vs non-SH & startec leak fix vs witness.
    {
        MockVrmEnv env;
        env.setReg16(0x48, 0, 0xe4, 0x0020u); // bit 5 set -> step 5
        R8Vrm2901 vrmSafe(static_cast<R8SmbusI2cTransport *>(&env), &env, true, 0x48,
                          R8ExecutionMode::SafeHardwareWrite);
        assert(vrmSafe.initialize() == 0 && vrmSafe.detectedStepMv() == 5 && env.stopDepth == 0);

        // (0x62 & 0x1f) != 7 returns 0 AND releases startEc cleanly in Safe mode!
        env.setReg16(0x48, 0, 0x62, 0x0000u);
        assert(approxEqual(vrmSafe.readVcore(1).scaledValue, 0.0));
        assert(env.stopDepth == 0 && env.stopWrites == env.startWrites);

        // writeVcore sets 0x62=0x5007 and 0x21=(mv-245)/5; invalid mv < 245 rejected.
        assert(vrmSafe.writeVcore(1, 0).error == -EINVAL);
        assert(vrmSafe.writeVcore(1, 1100).error == 0);
        assert(env.getReg16(0x48, 0, 0x62) == 0x5007u);
        assert(approxEqual(vrmSafe.readVcore(1).scaledValue, 1100.0));
        assert(vrmSafe.writeVcore(3, 1350).error == 0);
        assert(approxEqual(vrmSafe.readVcore(3).scaledValue, 1350.0));

        // FaithfulElfReplay witnesses startec leak on rail 2 when (0x62 & 0x1f) != 7.
        env.setReg16(0x48, 1, 0x62, 0x0001u);
        R8Vrm2901 vrmRep(static_cast<R8SmbusI2cTransport *>(&env), &env, true, 0x48,
                         R8ExecutionMode::FaithfulElfReplay);
        const unsigned depthBefore = env.stopDepth;
        assert(approxEqual(vrmRep.readVcore(2).scaledValue, 0.0));
        assert(env.stopDepth == depthBefore + 1u); // leaked!
        env.stopDepth = 0;

        // Non-Strix Halo: 490 + 10 * raw8.
        R8Vrm2901 vrmLegacy(static_cast<R8SmbusI2cTransport *>(&env), &env, false, 0x40,
                            R8ExecutionMode::SafeHardwareWrite);
        assert(vrmLegacy.writeVcore(1, 1290).error == 0);
        assert(approxEqual(vrmLegacy.readVcore(1).scaledValue, 1290.0));
    }

    // 5f. vrm1356::wr_svid_cmd exact 4B [0xfd] + [0xfe]=0x20/0x1d under R8EcArbitrationGuard!
    {
        MockLowLevelBus bus;
        bus.ecMode = true;
        bus.ecMailboxStatusScript = {0x80};
        R8EcPortTransport ec(bus);
        R8EcSmbusTransport ecSmb(ec);
        R8Vrm1356Svid vrm(&ecSmb, &ec, 0x40, &ecSmb);

        const auto res = vrm.writeSvidCmd(0x00, 0x33, 0x00000000u);
        assert(res.error == 0 && res.resumeError == 0 && res.writeAttempted);
        assert(ec.stopDepth() == 0 && ec.stopWriteCount() == 1 && ec.startWriteCount() == 1);

        // Verify exact EC bank-0 command sequence in ecRamWrites:
        // stopEc -> [0,0]=0x06 (page=0) -> [0,0]=0x0a (4B block to 0xfd: 00,33,00,00)
        // -> [0,0]=0x06 (0xfe=0x20) -> [0,0]=0x06 (0xfe=0x1d) -> startEc.
        std::vector<std::uint8_t> opcodes;
        for (const auto &wr : bus.ecRamWrites) {
            if (wr.first == MockLowLevelBus::ecKey(0, 0x00)) opcodes.push_back(wr.second);
        }
        assert(opcodes.size() == 4);
        assert(opcodes[0] == 0x06); // Wr_ECSMB_Byte [0x00]=0x00
        assert(opcodes[1] == 0x0a); // Wr_ECSMB_Block [0xfd]={0x00,0x33,0x00,0x00}
        assert(opcodes[2] == 0x06); // Wr_ECSMB_Byte [0xfe]=0x20
        assert(opcodes[3] == 0x06); // Wr_ECSMB_Byte [0xfe]=0x1d
        // Check exact 4-byte payload written into bank 0 [0x04..0x07] during step 2,
        // and final [0x03]=0xfe, [0x04]=0x1d!
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x03)] == 0xfe);
        assert(bus.ecRam[MockLowLevelBus::ecKey(0, 0x04)] == 0x1d);

        // Also verify payload order with non-zero (page=2, cmd=0x33, data=0xab) via MockVrmEnv.
        MockVrmEnv env;
        R8Vrm1356Svid vrmMock(&env, &env, 0x40);
        const auto res2 = vrmMock.writeSvidCmd(0x02, 0x33, 0x000000abu);
        assert(res2.error == 0 && env.stopDepth == 0);
        assert(env.trace.size() == 4);
        assert(env.trace[0].op == "wr8" && env.trace[0].cmd == 0x00 && env.trace[0].val == 0x02);
        assert(env.trace[1].op == "wrblk" && env.trace[1].cmd == 0xfd &&
               env.trace[1].block == std::vector<std::uint8_t>({0xab, 0x33, 0x02, 0x00}));
        assert(env.trace[2].op == "wr8" && env.trace[2].cmd == 0xfe && env.trace[2].val == 0x20);
        assert(env.trace[3].op == "wr8" && env.trace[3].cmd == 0xfe && env.trace[3].val == 0x1d);

        // Fault mid-sequence MUST abort remaining writes AND STILL release startEc!
        env.trace.clear();
        env.busOpCount = 0;
        env.failBusOpAt = 2; // fail on 0xfd block write
        const auto failRes = vrmMock.writeSvidCmd(0x00, 0x33, 0x00);
        assert(failRes.error == -EIO && env.stopDepth == 0);
        assert(env.trace.size() == 1); // never wrote 0xfe=0x20 or 0xfe=0x1d!
    }
}

// ===========================================================================
// Group 6: R8DynamicFreqController (GET_DYNAMIC_FREQ, SAGV guard, get_sa_pll_status)
// ===========================================================================
void testDynamicFreqController() {
    const std::uint64_t kMchbar = 0x00000002fed10000ULL;

    // 6a. GET_DYNAMIC_FREQ + SAGV switch for all 4 points (0->1, 1->2, 2->3, 3->1) + restore.
    for (std::uint8_t cur = 0; cur < 4; ++cur) {
        MockLowLevelBus bus;
        bus.memSeq[kMchbar + 0x5da4] = {0x80000022ULL, 0x00000000ULL, 0x00000000ULL, 0x00000000ULL};
        bus.mem[kMchbar + 0x5da0] = cur;
        // MSR 0x150: first read busy (bit 63), second ready, third post-poll final read.
        bus.msrSeq[0x150] = {0x8000000000000000ULL, 0x0000000000123456ULL, 0x0000000000123456ULL};

        R8DynamicFreqConfig cfg;
        cfg.mchbarBase = kMchbar;
        R8DynamicFreqController ctrl(bus, cfg);

        std::uint32_t outVal = 0;
        R8SagvReadTrace trace;
        const std::uint8_t target = static_cast<std::uint8_t>((cur << 5) | 0x03u);
        assert(ctrl.readMemTimingWithSagvGuard(0x12, target, 4, 0x0ff0ULL, outVal, &trace) == 0);
        assert(outVal == 0x45u);
        assert(trace.initialSagvPoint == cur);
        assert(trace.sagvSwitched && trace.sagvRestored && trace.restoreError == 0);
        const std::uint8_t expectedAlt = (cur == 3u) ? 1u : static_cast<std::uint8_t>(cur + 1u);
        assert(trace.alternateSagvPoint == expectedAlt);
        assert(trace.mailboxPolls == 2);
        assert(trace.ocMailboxPolls == 2);

        // Verify ALL MMIO writes hit kMchbar + offset (ZERO writes to physical 0x5da0/0x5da4!).
        for (const auto &op : bus.memLog) {
            if (op.write) assert(op.phys >= kMchbar && op.phys < kMchbar + 0x10000);
        }
        // Final SAGV write must restore original point `cur`.
        assert(bus.mem[kMchbar + 0x5da0] == cur);

        // Verify exact MSR 0x150 write command word.
        assert(!bus.msrLog.empty() && bus.msrLog[0].write && bus.msrLog[0].reg == 0x150);
        const std::uint64_t expectedCmd =
            (static_cast<std::uint64_t>(0x8000001eu | (0x12u << 8) | (static_cast<std::uint32_t>(target) << 16)) << 32);
        assert(bus.msrLog[0].value == expectedCmd);
    }

    // 6b. Non-matching SAGV point skips switch completely; MSR failure STILL restores SAGV!
    {
        MockLowLevelBus bus;
        bus.memSeq[kMchbar + 0x5da4] = {0x00000000ULL};
        bus.mem[kMchbar + 0x5da0] = 1u;
        bus.msrSeq[0x150] = {0x000000000000abcdULL, 0x000000000000abcdULL};

        R8DynamicFreqConfig cfg;
        cfg.mchbarBase = kMchbar;
        cfg.maxMailboxPolls = 5;
        cfg.maxOcMailboxPolls = 4;
        R8DynamicFreqController ctrl(bus, cfg);

        std::uint32_t outVal = 0;
        R8SagvReadTrace trace;
        assert(ctrl.readMemTimingWithSagvGuard(0x01, static_cast<std::uint8_t>(2u << 5), 0, 0xffffULL, outVal, &trace) == 0);
        assert(!trace.sagvSwitched && !trace.sagvRestored && outVal == 0xabcdu);

        // MSR timeout while switched MUST still restore original SAGV point 1!
        bus.msrSeq[0x150] = {0x8000000000000000ULL};
        bus.msrSeqIdx.clear();
        assert(ctrl.readMemTimingWithSagvGuard(0x01, static_cast<std::uint8_t>(1u << 5), 0, 0xffffULL, outVal, &trace) == -ETIMEDOUT);
        assert(outVal == 0);
        assert(trace.sagvSwitched && trace.sagvRestored && trace.restoreError == 0);
        assert(bus.mem[kMchbar + 0x5da0] == 1u);

        // GET_DYNAMIC_FREQ timeout returns -ETIMEDOUT (Safe) vs fall-through (Replay).
        bus.memSeq[kMchbar + 0x5da4] = {0x80000022ULL};
        bus.memSeqIdx.clear();
        std::uint8_t pt = 0x77;
        assert(ctrl.getDynamicFreq(pt) == -ETIMEDOUT && pt == 0);

        cfg.mode = R8ExecutionMode::FaithfulElfReplay;
        R8DynamicFreqController ctrlRep(bus, cfg);
        assert(ctrlRep.getDynamicFreq(pt) == 0 && pt == 1u);
    }

    // 6c. getSaPllStatus (Rd_MMIO64(0x5848) replacing removed get_ngu_freq; 0 -> 48 fallback!).
    {
        MockLowLevelBus bus;
        R8DynamicFreqConfig cfg;
        cfg.mchbarBase = kMchbar;
        R8DynamicFreqController ctrl(bus, cfg);

        bus.mem[kMchbar + 0x5848] = 0x340000002a000000ULL; // hi=52, mid=42
        R8SaPllStatus pll;
        assert(ctrl.getSaPllStatus(pll) == 0);
        assert(pll.rawNguRatio == 52u && pll.effectiveNguRatio == 52u && pll.midField == 42u);

        // Zero bits[63:56] MUST fall back to 48 (0x30), NOT old 30 (0x1e)!
        bus.mem[kMchbar + 0x5848] = 0x0000000018000000ULL;
        assert(ctrl.getSaPllStatus(pll) == 0);
        assert(pll.rawNguRatio == 0u && pll.effectiveNguRatio == 48u && pll.midField == 24u);
    }
}

// ===========================================================================
// Group 7: r8BusVrmActions() Offline Capture Decoding & Negative Checks
// ===========================================================================
void testBusVrmPanelActions() {
    const PanelActionTable &table = r8BusVrmActions();
    assert(table.entries != nullptr && table.count == 5);
    assert(findPanelActionInTable(table, "global", "r8-ec-i2c-transport") != nullptr);
    assert(findPanelActionInTable(table, "nvl", "r8-nvl-i2c-master") != nullptr);
    assert(findPanelActionInTable(table, "global", "r8-mb-smb-probe") != nullptr);
    assert(findPanelActionInTable(table, "global", "r8-vrm-controller") != nullptr);
    assert(findPanelActionInTable(table, "nvl", "r8-dynamic-freq") != nullptr);
    assert(findPanelActionInTable(table, "global", "nonexistent") == nullptr);

    auto runAction = [&](const char *board, const char *action, const std::string &inputsJson) {
        const PanelAction *pa = findPanelActionInTable(table, board, action);
        assert(pa != nullptr && !pa->editable);
        BoardPanelResult res;
        res.board = board;
        res.action = action;
        const auto parsed = capture_json::Parser(inputsJson).parse();
        pa->decode(parsed, res, nullptr);
        return res;
    };

    auto findField = [](const BoardPanelResult &r, const std::string &id) -> const BoardPanelField * {
        for (const auto &f : r.fields) {
            if (f.control == id) return &f;
        }
        return nullptr;
    };

    // 1. r8-ec-i2c-transport (safe balanced nesting).
    {
        const auto r = runAction("global", "r8-ec-i2c-transport",
            "{\"mode\":\"safe\",\"addr\":64,\"reg\":1,\"status\":[0,128],\"payload\":[17,34,51,68]}");
        assert(findField(r, "rc")->raw == "0");
        assert(findField(r, "ec_arb_writes")->raw == "1/1");
        assert(findField(r, "payload")->raw == "11223344");
    }

    // 2. r8-nvl-i2c-master (MST_ACTIVITY busy rejected in safe, bypassed in replay).
    {
        const auto rSafe = runAction("nvl", "r8-nvl-i2c-master",
            "{\"mode\":\"safe\",\"addr\":64,\"cmd\":153,\"ic_status\":\"0x21\",\"raw_intr\":\"0x10\",\"abrt_src\":\"0x0\",\"rx_byte\":90}");
        assert(findField(rSafe, "rc")->display == "error");
        const auto rRep = runAction("nvl", "r8-nvl-i2c-master",
            "{\"mode\":\"replay\",\"addr\":64,\"cmd\":153,\"ic_status\":\"0x21\",\"raw_intr\":\"0x10\",\"abrt_src\":\"0x0\",\"rx_byte\":90}");
        assert(findField(rRep, "rc")->raw == "0" && findField(rRep, "rx_byte")->display == "90");
    }

    // 3. r8-mb-smb-probe (NVL MMIO timeout -> bus_error in safe, hit in replay).
    {
        const auto rSafe = runAction("global", "r8-mb-smb-probe",
            "{\"mode\":\"safe\",\"is_nvl\":true,\"is_arl\":false,\"addr\":32,\"hst_sts\":[0,1,1,1,1]}");
        assert(findField(rSafe, "pci_did")->raw == "0x6e23");
        assert(findField(rSafe, "probe_status")->raw == "bus_error");

        const auto rHit = runAction("global", "r8-mb-smb-probe",
            "{\"mode\":\"safe\",\"is_nvl\":false,\"is_arl\":true,\"addr\":32,\"hst_sts\":[0,2]}");
        assert(findField(rHit, "pci_did")->raw == "0x7f23");
        assert(findField(rHit, "probe_status")->raw == "hit");
    }

    // 4. r8-vrm-controller (LINEAR11 safe vs replay, and checkvrm NVL 0x5254 -> 0x17).
    {
        const auto rLinSafe = runAction("global", "r8-vrm-controller",
            "{\"mode\":\"safe\",\"controller\":\"vrm3701_linear11\",\"raw_iout\":\"0xe8c8\"}");
        assert(std::stod(findField(rLinSafe, "raw_iout")->display) == 25.0);

        const auto rLinRep = runAction("global", "r8-vrm-controller",
            "{\"mode\":\"replay\",\"controller\":\"vrm3701_linear11\",\"raw_iout\":\"0xe8c8\"}");
        assert(std::stod(findField(rLinRep, "raw_iout")->display) == 0.0);

        const auto rChk = runAction("global", "r8-vrm-controller",
            "{\"mode\":\"safe\",\"controller\":\"checkvrm\",\"is_strix_halo\":false,\"is_nvl\":true,\"mobo\":\"NVL\",\"probe_sts\":128,\"mfr_id\":\"0x5254\"}");
        assert(findField(rChk, "vrm_code")->raw == "0x17");
        assert(findField(rChk, "vrm_code")->display == "vrm3701");
        assert(findField(rChk, "type_id")->raw == "0x0e76");
    }

    // 5. r8-dynamic-freq (SAGV point 3 -> 1 -> restored, SA PLL zero-fallback 48).
    {
        const auto rDyn = runAction("nvl", "r8-dynamic-freq",
            "{\"mode\":\"safe\",\"mchbar\":\"0x2fed10000\",\"cur_sagv\":3,\"reg\":18,\"target\":99,\"shift\":4,\"mask\":\"0x0ff0\",\"msr_150_reply\":\"0x0000000000000450\",\"sa_pll_raw\":\"0x0000000018000000\"}");
        assert(findField(rDyn, "sagv_switch")->raw == "3/1/yes");
        assert(findField(rDyn, "timing_val")->raw == "69");
        assert(findField(rDyn, "sa_pll_ngu")->display == "48");
        assert(findField(rDyn, "sa_pll_mid")->raw == "24");
    }

    // Mutation/negative test: non-empty edit override on read-only action MUST throw!
    {
        bool threw = false;
        try {
            const PanelAction *pa = findPanelActionInTable(table, "nvl", "r8-dynamic-freq");
            BoardPanelResult res;
            std::map<std::string, std::string> badEdits;
            badEdits["x"] = "1";
            const auto parsed = capture_json::Parser("{\"mode\":\"safe\"}").parse();
            pa->decode(parsed, res, &badEdits);
        } catch (const std::invalid_argument &) {
            threw = true;
        }
        assert(threw);
    }
}

// ===========================================================================
// Group 8: R8Vrm2206 (TypeVrm2206 = 0x089e, vrmCode = 0x0e, addr 0x86)
// ===========================================================================
void testVrm2206() {
    // 8a. Factory null guard + default address + setAddress + selectLoop bounds.
    {
        R8VrmFactoryDeps emptyDeps;
        assert(!R8VrmFactory::createByTypeId(R8VrmFactory::TypeVrm2206, emptyDeps));
        assert(!R8VrmFactory::createByVrmCode(0x0eu, emptyDeps));

        MockVrmEnv env;
        R8Vrm2206 vrm(&env, &env);
        assert(vrm.family() == R8VrmFamily::Vrm2206);
        assert(vrm.address() == 0x86u);
        assert(vrm.voutExponent() == -9 && !vrm.isVoutModeCalibrated());
        assert(vrm.selectLoop(2u) == -EINVAL);
        const std::size_t traceBeforeBadPage = env.trace.size();
        assert(vrm.setLoopOrPage(2u) == -EINVAL);
        assert(vrm.setLoopOrPage(3u) == -EINVAL);
        assert(env.trace.size() == traceBeforeBadPage);
        assert(vrm.selectLoop(1u) == 0 && vrm.currentLoop() == 1u && env.currentPage[0x86u] == 1u);
        assert(env.stopDepth == 0u);

        vrm.setAddress(0x88u);
        assert(vrm.address() == 0x88u);
        assert(vrm.selectLoop(0u) == 0 && env.currentPage[0x88u] == 0u);
    }

    // 8b. Lazy VOUT_MODE calibration (default -9 when unseeded, cached once, explicit recalibration).
    {
        MockVrmEnv env;
        env.setReg16(0x86u, 0u, 0x8bu, 0x0266u); // 614 * 2^-9 * 1000 = 1199.21875 mV
        R8Vrm2206 vrm(&env, &env);

        // First READ_VOUT lazily reads reg 0x20 (unseeded 0 -> fallback -9).
        const auto v1 = vrm.readWord(0x8bu);
        assert(v1.error == 0 && vrm.isVoutModeCalibrated() && vrm.voutExponent() == -9);
        assert(approxEqual(v1.scaledValue, 1199.21875));
        unsigned modeReads = 0;
        for (const auto &t : env.trace) {
            if (t.op == "rd8" && t.cmd == 0x20u) ++modeReads;
        }
        assert(modeReads == 1u);

        // Second READ_VOUT must NOT re-read VOUT_MODE 0x20.
        const auto v2 = vrm.readWord(0x8bu);
        assert(v2.error == 0 && approxEqual(v2.scaledValue, 1199.21875));
        modeReads = 0;
        for (const auto &t : env.trace) {
            if (t.op == "rd8" && t.cmd == 0x20u) ++modeReads;
        }
        assert(modeReads == 1u);

        // Explicit calibrateVoutMode with VOUT_MODE = 0x16 (5-bit signed exp = -10).
        env.setReg8(0x86u, 0u, 0x20u, 0x16u);
        assert(vrm.calibrateVoutMode() == 0 && vrm.voutExponent() == -10);
        // Upper bits above 0x3ff masked per ELF `and edx, 0x3ff`: 0xfc00 | 921 -> 921 * 2^-10 * 1000 = 899.4140625 mV.
        env.setReg16(0x86u, 0u, 0x8bu, static_cast<std::uint16_t>(0xfc00u | 921u));
        const auto v3 = vrm.getVout(1u);
        assert(v3.error == 0 && approxEqual(v3.scaledValue, 899.4140625));

        // Positive 5-bit exponent: VOUT_MODE = 0x01 (+1) -> 1 * 2^1 * 1000 = 2000.0 mV.
        env.setReg8(0x86u, 0u, 0x20u, 0x01u);
        assert(vrm.calibrateVoutMode() == 0 && vrm.voutExponent() == 1);
        env.setReg16(0x86u, 0u, 0x8bu, 0x0001u);
        assert(approxEqual(vrm.readWord(0x8bu).scaledValue, 2000.0));
        assert(env.stopDepth == 0u);
    }

    // 8c. SafeHardwareWrite: dual-loop PMBus telemetry, ASP2206 loop-1 POUT /16 vs Linear11,
    //     standard PMBus 0x89/0x97 Linear11 input metrics (ignoring 0x8e/0x93) & 0xFFFF sentinel.
    {
        MockVrmEnv env;
        env.setReg8(0x86u, 0u, 0x20u, 0x17u); // exp = -9

        // Loop 0 (page 0) telemetry
        env.setReg16(0x86u, 0u, 0x8bu, 512u); // 1000.0 mV
        env.setReg16(0x86u, 0u, 0x8cu, static_cast<std::uint16_t>((29u << 11) | 200u)); // Linear11: 200 * 2^-3 = 25.0 A
        env.setReg16(0x86u, 0u, 0x96u, 0x0019u); // Loop 0 POUT: (25 & 0x3ff) * 2 = 50.0 W
        env.setReg16(0x86u, 0u, 0x8du, 64u); // Linear11: 64 * 2^0 = 64.0 C

        // Loop 1 (page 1) telemetry
        env.setReg16(0x86u, 1u, 0x8bu, 640u); // 1250.0 mV
        env.setReg16(0x86u, 1u, 0x8cu, static_cast<std::uint16_t>((30u << 11) | 120u)); // Linear11: 120 * 2^-2 = 30.0 A
        env.setReg16(0x86u, 1u, 0x96u, 0x00e0u); // Loop 1 POUT: exp==0 fixed-point 1/16 W -> 224/16 = 14.0 W
        env.setReg16(0x86u, 1u, 0x8du, static_cast<std::uint16_t>((31u << 11) | 115u)); // Linear11: 115 * 2^-1 = 57.5 C

        // Shared page-0 input telemetry:
        //   VIN (0x88), MP2857 MFR_READ_IIN_EST (0x8e) & MFR_READ_PIN_EST (0x93) Linear11,
        //   plus unpopulated/noise-floor standard PMBus 0x89 (0.125 A) & 0x97 (2.0 W).
        env.setReg16(0x86u, 0u, 0x88u, static_cast<std::uint16_t>((28u << 11) | 192u)); // 192 * 2^-4 * 1000 = 12000.0 mV
        env.setReg16(0x86u, 0u, 0x8eu, 0xe8a3u); // MP2857 live load: exp=-3, mant=163 -> 20.375 A
        env.setReg16(0x86u, 0u, 0x93u, 0x181fu); // MP2857 live load: exp=+3, mant=31  -> 248.0 W
        env.setReg16(0x86u, 0u, 0x89u, 0xe801u); // Unpopulated IINSEN noise floor: 0.125 A
        env.setReg16(0x86u, 0u, 0x97u, 0x0002u); // Unpopulated IINSEN noise floor: 2.0 W

        R8Vrm2206 vrm(&env, &env, R8Vrm2206::DefaultAddress, R8ExecutionMode::SafeHardwareWrite);
        assert(vrm.executionMode() == R8ExecutionMode::SafeHardwareWrite);
        env.ecStoppedAtOp.clear();

        // Page 0 Pout: 0x0019 -> 50 W, live 0x1819 -> 50 W, plus high-bit mask check (0xe000 | 125 -> 250 W).
        assert(vrm.selectLoop(0u) == 0);
        assert(approxEqual(vrm.readWord(0x8bu).scaledValue, 1000.0));
        assert(approxEqual(vrm.readWord(0x8cu).scaledValue, 25.0));
        assert(approxEqual(vrm.readWord(0x96u).scaledValue, 50.0));
        assert(approxEqual(vrm.getPout(1u).scaledValue, 50.0));
        assert(approxEqual(vrm.readWord(0x8du).scaledValue, 64.0));
        env.setReg16(0x86u, 0u, 0x96u, 0x1819u); // ASP2206 live Page 0 VCore (+3 header, mant=25 -> 50 W)
        assert(approxEqual(vrm.readWord(0x96u).scaledValue, 50.0));
        env.setReg16(0x86u, 0u, 0x96u, static_cast<std::uint16_t>(0xe000u | 125u));
        assert(approxEqual(vrm.readWord(0x96u).scaledValue, 250.0));

        // Page 1 Pout (SafeHardwareWrite):
        //   - (raw & 0xf800) == 0x1800 -> (raw & 0x03ff) * 0.5 W (live 9950X3D2 0x1821 -> 16.5 W,
        //     9950X 0x181C -> 14.0 W, 0x1c21 -> 16.5 W, 0x1800 -> 0.0 W);
        //   - (raw & 0xf800) == 0x0000 -> (raw & 0x07ff) / 16.0 W (0x00E0 -> 14.0 W);
        //   - negative-exponent Linear11 -> r8DecodeLinear11 (0xE0E0 -> 14.0 W, 0xF050 -> 20.0 W, 0xF064 -> 25.0 W).
        assert(vrm.selectLoop(1u) == 0);
        assert(approxEqual(vrm.readWord(0x8bu).scaledValue, 1250.0));
        assert(approxEqual(vrm.readWord(0x8cu).scaledValue, 30.0));
        assert(approxEqual(vrm.readWord(0x96u).scaledValue, 14.0));
        assert(approxEqual(vrm.getPout(2u).scaledValue, 14.0));
        assert(approxEqual(vrm.readWord(0x8du).scaledValue, 57.5));

        env.setReg16(0x86u, 1u, 0x96u, 0x1821u); // live 9950X3D2 VSOC: (0x21 = 33) * 0.5 = 16.5 W
        const auto p1821 = vrm.readWord(0x96u);
        assert(p1821.error == 0 && p1821.rawValue == 0x1821u && approxEqual(p1821.scaledValue, 16.5));
        assert(approxEqual(vrm.getPout(2u).scaledValue, 16.5));
        env.setReg16(0x86u, 1u, 0x96u, 0x181cu); // live 9950X VSOC: (0x1c = 28) * 0.5 = 14.0 W
        assert(approxEqual(vrm.readWord(0x96u).scaledValue, 14.0));
        assert(approxEqual(vrm.getPout(2u).scaledValue, 14.0));
        env.setReg16(0x86u, 1u, 0x96u, 0x1c21u); // bit 10 masked by 0x03ff -> 33 * 0.5 = 16.5 W
        assert(approxEqual(vrm.readWord(0x96u).scaledValue, 16.5));
        env.setReg16(0x86u, 1u, 0x96u, 0x1800u); // zero mantissa -> 0.0 W
        assert(approxEqual(vrm.readWord(0x96u).scaledValue, 0.0));

        env.setReg16(0x86u, 1u, 0x96u, 0xe0e0u); // Linear11: exp=-4 (28), mant=224 -> 14.0 W
        assert(approxEqual(vrm.readWord(0x96u).scaledValue, 14.0));
        assert(approxEqual(vrm.getPout(2u).scaledValue, 14.0));
        env.setReg16(0x86u, 1u, 0x96u, 0xf050u); // Linear11: exp=-2 (30), mant=80 -> 20.0 W
        assert(approxEqual(vrm.readWord(0x96u).scaledValue, 20.0));
        env.setReg16(0x86u, 1u, 0x96u, static_cast<std::uint16_t>((30u << 11) | 100u)); // Linear11: 100 * 2^-2 = 25.0 W
        assert(approxEqual(vrm.readWord(0x96u).scaledValue, 25.0));

        // Even while loop 1 is selected, VIN / IIN / PIN switch PAGE=0.
        // SafeHardwareWrite reads MP2857 MFR_READ_IIN_EST (0x8e) & MFR_READ_PIN_EST (0x93)
        // via standard PMBus Linear11 first, ignoring noise-floor 0x89 (0.125 A) / 0x97 (2 W).
        assert(approxEqual(vrm.readWord(0x88u).scaledValue, 12000.0));
        assert(approxEqual(vrm.getVin(2u).scaledValue, 12000.0));

        const auto iinLoad = vrm.readWord(0x89u);
        assert(iinLoad.error == 0 && iinLoad.rawValue == 0xe8a3u && approxEqual(iinLoad.scaledValue, 20.375));
        assert(approxEqual(vrm.getIin(1u).scaledValue, 20.375));
        assert(approxEqual(vrm.getIin(2u).scaledValue, 20.375));
        assert(approxEqual(vrm.readWord(0x8eu).scaledValue, 20.375));

        const auto pinLoad = vrm.readWord(0x97u);
        assert(pinLoad.error == 0 && pinLoad.rawValue == 0x181fu && approxEqual(pinLoad.scaledValue, 248.0));
        assert(approxEqual(vrm.getPin(1u).scaledValue, 248.0));
        assert(approxEqual(vrm.getPin(2u).scaledValue, 248.0));
        assert(approxEqual(vrm.readWord(0x93u).scaledValue, 248.0));

        // Live MP2857 idle values: 0xe823 -> 35 * 2^-3 = 4.375 A; 0x1807 -> 7 * 2^+3 = 56.0 W.
        env.setReg16(0x86u, 0u, 0x8eu, 0xe823u);
        env.setReg16(0x86u, 0u, 0x93u, 0x1807u);
        assert(approxEqual(vrm.getIin(1u).scaledValue, 4.375));
        assert(approxEqual(vrm.readWord(0x8eu).scaledValue, 4.375));
        assert(approxEqual(vrm.getPin(1u).scaledValue, 56.0));
        assert(approxEqual(vrm.readWord(0x93u).scaledValue, 56.0));

        // Fallback to standard PMBus 0x89 / 0x97 ONLY when 0x8e / 0x93 return 0x0000, 0xffff, or -ENOTSUP.
        env.setReg16(0x86u, 0u, 0x89u, static_cast<std::uint16_t>((29u << 11) | 40u));  // 5.0 A
        env.setReg16(0x86u, 0u, 0x97u, static_cast<std::uint16_t>((31u << 11) | 135u)); // 67.5 W
        env.setReg16(0x86u, 0u, 0x8eu, 0x0000u);
        env.setReg16(0x86u, 0u, 0x93u, 0x0000u);
        assert(approxEqual(vrm.readWord(0x89u).scaledValue, 5.0));
        assert(approxEqual(vrm.getIin(1u).scaledValue, 5.0));
        assert(approxEqual(vrm.readWord(0x97u).scaledValue, 67.5));
        assert(approxEqual(vrm.getPin(1u).scaledValue, 67.5));

        env.setReg16(0x86u, 0u, 0x8eu, 0xffffu);
        env.setReg16(0x86u, 0u, 0x93u, 0xffffu);
        assert(approxEqual(vrm.readWord(0x8eu).scaledValue, 0.0));
        assert(approxEqual(vrm.readWord(0x93u).scaledValue, 0.0));
        assert(approxEqual(vrm.readWord(0x89u).scaledValue, 5.0));
        assert(approxEqual(vrm.getIin(1u).scaledValue, 5.0));
        assert(approxEqual(vrm.readWord(0x97u).scaledValue, 67.5));
        assert(approxEqual(vrm.getPin(1u).scaledValue, 67.5));

        env.failReadWordByCmd[0x8eu] = -ENOTSUP;
        env.failReadWordByCmd[0x93u] = -ENOTSUP;
        assert(approxEqual(vrm.getIin(1u).scaledValue, 5.0));
        assert(approxEqual(vrm.getPin(1u).scaledValue, 67.5));

        // Real bus errors (-EIO) on 0x8e / 0x93 MUST NOT be swallowed!
        env.failReadWordByCmd[0x8eu] = -EIO;
        env.failReadWordByCmd[0x93u] = -EIO;
        assert(vrm.readWord(0x89u).error == -EIO);
        assert(vrm.readWord(0x97u).error == -EIO);
        env.failReadWordByCmd.clear();

        // Both 0x8e/0x89 (and 0x93/0x97) zero or 0xFFFF -> 0.0 without error.
        env.setReg16(0x86u, 0u, 0x8eu, 0x0000u);
        env.setReg16(0x86u, 0u, 0x89u, 0x0000u);
        env.setReg16(0x86u, 0u, 0x93u, 0x0000u);
        env.setReg16(0x86u, 0u, 0x97u, 0x0000u);
        assert(approxEqual(vrm.getIin(1u).scaledValue, 0.0));
        assert(approxEqual(vrm.getPin(1u).scaledValue, 0.0));

        env.setReg16(0x86u, 0u, 0x8eu, 0xffffu);
        env.setReg16(0x86u, 0u, 0x89u, 0xffffu);
        env.setReg16(0x86u, 0u, 0x93u, 0xffffu);
        env.setReg16(0x86u, 0u, 0x97u, 0xffffu);
        const auto iinUnsp = vrm.getIin(1u);
        const auto pinUnsp = vrm.getPin(1u);
        assert(iinUnsp.error == 0 && iinUnsp.rawValue == 0xffffu && approxEqual(iinUnsp.scaledValue, 0.0));
        assert(pinUnsp.error == 0 && pinUnsp.rawValue == 0xffffu && approxEqual(pinUnsp.scaledValue, 0.0));
        assert(approxEqual(vrm.readWord(0x89u).scaledValue, 0.0));
        assert(approxEqual(vrm.readWord(0x97u).scaledValue, 0.0));

        // writeByte/writeWord passthrough, readVcore, readOcp, and disableOcp(1).
        assert(vrm.writeByte(0x00u, 0x00u).error == 0 && vrm.currentLoop() == 0u);
        assert(vrm.writeWord(0x21u, 171u).error == 0); // 171*5 + 245 = 1100 mV
        assert(approxEqual(vrm.readVcore(1u).scaledValue, 1100.0));
        env.setReg16(0x86u, 2u, 0x09u, 0x2805u); // hi=0x28=40 -> 40*8 = 320 A
        env.setReg16(0x86u, 2u, 0x19u, 0x3201u); // hi=0x32=50 -> 50*2 = 100 A
        assert(approxEqual(vrm.readOcp(1u).scaledValue, 320.0));
        assert(approxEqual(vrm.readOcp(2u).scaledValue, 100.0));

        env.setReg16(0x86u, 0u, 0xc3u, 0x0010u);
        const auto disRes = vrm.disableOcp(1u);
        assert(disRes.error == 0 && disRes.writeAttempted);
        assert(env.getReg16(0x86u, 0u, 0xc3u) == 0x0012u);
        assert(env.getReg16(0x86u, 2u, 0x02u) == 0xffffu);
        assert(env.getReg16(0x86u, 2u, 0x09u) == 0xff05u);
        assert(vrm.disableOcp(2u).error == -EINVAL);
        assert(vrm.readDword(0x01u).error == -ENOTSUP);
        assert(vrm.writeDword(0x01u, 0u).error == -ENOTSUP);
        assert(vrm.writeSvidCmd(0u, 0x33u, 0u).error == -ENOTSUP);

        // Every single bus operation ran under balanced EC arbitration!
        for (bool stopped : env.ecStoppedAtOp) assert(stopped);
        assert(env.stopDepth == 0u && env.stopWrites == env.startWrites);
    }

    // 8d. FaithfulElfReplay: exact bit-for-bit original ELF parity for loop-1 POUT and 0x8e/0x93 IIN/PIN.
    {
        MockVrmEnv env;
        env.setReg8(0x86u, 0u, 0x20u, 0x17u); // exp = -9
        env.setReg16(0x86u, 0u, 0x96u, 0x0019u); // Loop 0 POUT: 25 * 2 = 50.0 W
        env.setReg16(0x86u, 1u, 0x96u, 0x00e0u); // Loop 1 POUT: ELF Linear11 (exp=0) -> 224.0 W
        env.setReg16(0x86u, 0u, 0x8eu, 35u);     // ELF [rbx+0x1cc] READ_IIN = 35
        env.setReg16(0x86u, 0u, 0x93u, 7u);      // ELF [rbx+0x1ce] READ_PIN = 7
        env.setReg16(0x86u, 0u, 0x89u, static_cast<std::uint16_t>((29u << 11) | 40u));  // 5.0 A Linear11
        env.setReg16(0x86u, 0u, 0x97u, static_cast<std::uint16_t>((31u << 11) | 135u)); // 67.5 W Linear11

        R8Vrm2206 vrmRep(&env, &env, R8Vrm2206::DefaultAddress, R8ExecutionMode::FaithfulElfReplay);
        assert(vrmRep.executionMode() == R8ExecutionMode::FaithfulElfReplay);
        env.ecStoppedAtOp.clear();

        // Loop 0 POUT unchanged (50.0 W); Loop 1 POUT keeps exact ELF 0x3bac10 Linear11:
        //   0x00E0 -> 224.0 W, 0x1821 -> 33 * 2^3 = 264.0 W, 0x181C -> 28 * 2^3 = 224.0 W.
        assert(vrmRep.selectLoop(0u) == 0);
        assert(approxEqual(vrmRep.readWord(0x96u).scaledValue, 50.0));
        assert(vrmRep.selectLoop(1u) == 0);
        assert(approxEqual(vrmRep.readWord(0x96u).scaledValue, 224.0));
        assert(approxEqual(vrmRep.getPout(2u).scaledValue, 224.0));

        env.setReg16(0x86u, 1u, 0x96u, 0x1821u);
        assert(approxEqual(vrmRep.readWord(0x96u).scaledValue, 264.0));
        assert(approxEqual(vrmRep.getPout(2u).scaledValue, 264.0));
        env.setReg16(0x86u, 1u, 0x96u, 0x181cu);
        assert(approxEqual(vrmRep.readWord(0x96u).scaledValue, 224.0));
        assert(approxEqual(vrmRep.getPout(2u).scaledValue, 224.0));

        // getIin()/getPin() read ELF 0x8e (35.0) and 0x93 (7.0); readWord(0x89/0x97) prefer 0x8e/0x93.
        assert(approxEqual(vrmRep.getIin(1u).scaledValue, 35.0));
        assert(approxEqual(vrmRep.getIin(2u).scaledValue, 35.0));
        assert(approxEqual(vrmRep.readWord(0x89u).scaledValue, 35.0));
        assert(approxEqual(vrmRep.readWord(0x8eu).scaledValue, 35.0));
        assert(approxEqual(vrmRep.getPin(1u).scaledValue, 7.0));
        assert(approxEqual(vrmRep.getPin(2u).scaledValue, 7.0));
        assert(approxEqual(vrmRep.readWord(0x97u).scaledValue, 7.0));
        assert(approxEqual(vrmRep.readWord(0x93u).scaledValue, 7.0));

        // High bits masked (& 0x7ff) — including live MP2857 0xe8a3 -> 163.0 and 0x181f -> 31.0 —
        // and fallback to 0x89/0x97 when ELF 0x8e/0x93 are zero.
        env.setReg16(0x86u, 0u, 0x8eu, 0xe8a3u);
        env.setReg16(0x86u, 0u, 0x93u, 0x181fu);
        assert(approxEqual(vrmRep.getIin(1u).scaledValue, 163.0));
        assert(approxEqual(vrmRep.readWord(0x89u).scaledValue, 163.0));
        assert(approxEqual(vrmRep.readWord(0x8eu).scaledValue, 163.0));
        assert(approxEqual(vrmRep.getPin(1u).scaledValue, 31.0));
        assert(approxEqual(vrmRep.readWord(0x97u).scaledValue, 31.0));
        assert(approxEqual(vrmRep.readWord(0x93u).scaledValue, 31.0));

        env.setReg16(0x86u, 0u, 0x8eu, static_cast<std::uint16_t>(0x8000u | 22u));
        env.setReg16(0x86u, 0u, 0x93u, static_cast<std::uint16_t>(0x8000u | 260u));
        assert(approxEqual(vrmRep.getIin(1u).scaledValue, 22.0));
        assert(approxEqual(vrmRep.getPin(1u).scaledValue, 260.0));

        env.setReg16(0x86u, 0u, 0x8eu, 0u);
        env.setReg16(0x86u, 0u, 0x89u, 18u);
        env.setReg16(0x86u, 0u, 0x93u, 0u);
        env.setReg16(0x86u, 0u, 0x97u, 215u);
        assert(approxEqual(vrmRep.readWord(0x89u).scaledValue, 18.0));
        assert(approxEqual(vrmRep.readWord(0x97u).scaledValue, 215.0));

        for (bool stopped : env.ecStoppedAtOp) assert(stopped);
        assert(env.stopDepth == 0u && env.stopWrites == env.startWrites);
    }
}

// ===========================================================================
// Group 9: R8AmdFchSmbTransport (RW_MMIO_AMD PIIX4 Port I/O) & R9 Bundle Wiring
// ===========================================================================
void testAmdFchSmbTransport() {
    // 9a. PCI 0:20.0 discovery + MMIO 0xFED80300 SmbusAsfIoBase resolution + fallback.
    {
        MockLowLevelBus bus;
        R8AmdFchSmbConfig cfg;

        // Non-AMD vendor -> -ENODEV.
        bus.pci[MockLowLevelBus::pciKey(0u, 0x14u, 0u, 0x00u)] = 0x7f238086u;
        assert(R8AmdFchSmbTransport::discover(bus, cfg) == -ENODEV);

        // Absent PCI device (0xffffffff) -> -ENODEV.
        bus.pci[MockLowLevelBus::pciKey(0u, 0x14u, 0u, 0x00u)] = 0xffffffffu;
        assert(R8AmdFchSmbTransport::discover(bus, cfg) == -ENODEV);

        // AMD 1022:790b with MMIO 0xFED80300 encoding ioBase 0x1200.
        bus.pci[MockLowLevelBus::pciKey(0u, 0x14u, 0u, 0x00u)] = 0x790b1022u;
        bus.mem[0xfed80300ULL] = 0x00001201ULL;
        assert(R8AmdFchSmbTransport::discover(bus, cfg) == 0);
        assert(cfg.pciDeviceId == 0x790bu && cfg.ioBase == 0x1200u);

        // AMD 1022:780b with zero / invalid MMIO -> fallback 0x0B00.
        bus.pci[MockLowLevelBus::pciKey(0u, 0x14u, 0u, 0x00u)] = 0x780b1022u;
        bus.mem[0xfed80300ULL] = 0x00000000ULL;
        assert(R8AmdFchSmbTransport::discover(bus, cfg) == 0);
        assert(cfg.pciDeviceId == 0x780bu && cfg.ioBase == 0x0b00u);

        bus.mem[0xfed80300ULL] = 0xffffffffULL;
        assert(R8AmdFchSmbTransport::discover(bus, cfg) == 0);
        assert(cfg.ioBase == 0x0b00u);
    }

    // 9b. PIIX4 Port I/O protocol: st==0xFF, probeAddress (Hit/Miss/BusError), byte/word/block/txRx.
    {
        MockLowLevelBus bus;
        R8AmdFchSmbConfig cfg;
        cfg.ioBase = 0x0b00u;
        cfg.maxBusyPolls = 4u;
        cfg.maxDonePolls = 4u;
        cfg.pollDelayUs = 10u;
        R8AmdFchSmbTransport smb(bus, cfg);
        R8BusStatus diag;

        // Absent hardware port (0xFF) -> immediate BusError / -ENODEV.
        bus.io[0x0b00u] = 0xffu;
        assert(smb.probeAddress(0x50u, &diag) == R8BusProbeStatus::BusError && diag.error == -ENODEV);
        std::uint8_t b = 0xaau;
        assert(smb.readByte(0x50u, 0x01u, b, &diag) == -ENODEV && b == 0u);

        // probeAddress Hit (idle 0x00 -> INTR 0x02).
        bus.ioSeq[0x0b00u] = {0x00u, 0x02u};
        bus.ioSeqIdx.clear();
        assert(smb.probeAddress(0xa0u, &diag) == R8BusProbeStatus::Hit && diag.error == 0);
        assert(bus.io[0x0b04u] == 0xa1u); // (0xa0 & 0xfe) | 1
        assert(bus.io[0x0b03u] == 0x00u); // reg 0x00
        assert(bus.io[0x0b02u] == 0x48u); // (ByteData=2 << 2) | START=0x40
        assert(bus.io[0x0b00u] == 0x1eu); // status cleared

        // probeAddress Miss (DEV_ERR 0x04 -> -ENXIO -> Miss).
        bus.ioSeq[0x0b00u] = {0x00u, 0x04u};
        bus.ioSeqIdx.clear();
        assert(smb.probeAddress(0xa2u, &diag) == R8BusProbeStatus::Miss && diag.error == -ENXIO);

        // probeAddress BusError (BUS_ERR 0x08 -> -EIO -> BusError; timeout -> -ETIMEDOUT -> BusError).
        bus.ioSeq[0x0b00u] = {0x00u, 0x08u};
        bus.ioSeqIdx.clear();
        assert(smb.probeAddress(0xa2u, &diag) == R8BusProbeStatus::BusError && diag.error == -EIO);

        bus.ioSeq[0x0b00u] = {0x00u, 0x01u, 0x01u, 0x01u, 0x01u};
        bus.ioSeqIdx.clear();
        assert(smb.probeAddress(0xa2u, &diag) == R8BusProbeStatus::BusError && diag.error == -ETIMEDOUT);

        // readByte / writeByte (with busy wait before idle + completion after 1 busy poll).
        bus.ioSeq[0x0b00u] = {0x01u, 0x00u, 0x01u, 0x02u};
        bus.ioSeqIdx.clear();
        bus.io[0x0b05u] = 0x5cu;
        assert(smb.readByte(0xa0u, 0x12u, b, &diag) == 0 && b == 0x5cu);
        assert(bus.io[0x0b04u] == 0xa1u && bus.io[0x0b03u] == 0x12u && bus.io[0x0b02u] == 0x48u);

        bus.ioSeq[0x0b00u] = {0x00u, 0x02u};
        bus.ioSeqIdx.clear();
        assert(smb.writeByte(0xa0u, 0x13u, 0x7eu, &diag) == 0);
        assert(bus.io[0x0b04u] == 0xa0u && bus.io[0x0b03u] == 0x13u &&
               bus.io[0x0b05u] == 0x7eu && bus.io[0x0b02u] == 0x48u);

        // readWord / writeWord (proto=3 -> 0x4c, little-endian DAT0/DAT1).
        bus.ioSeq[0x0b00u] = {0x00u, 0x02u};
        bus.ioSeqIdx.clear();
        bus.io[0x0b05u] = 0x34u;
        bus.io[0x0b06u] = 0x12u;
        std::uint16_t w = 0;
        assert(smb.readWord(0x86u, 0x8bu, w, &diag) == 0 && w == 0x1234u);
        assert(bus.io[0x0b02u] == 0x4cu);

        bus.ioSeq[0x0b00u] = {0x00u, 0x02u};
        bus.ioSeqIdx.clear();
        assert(smb.writeWord(0x86u, 0x21u, 0xabcdU, &diag) == 0);
        assert(bus.io[0x0b05u] == 0xcdu && bus.io[0x0b06u] == 0xabu && bus.io[0x0b02u] == 0x4cu);

        // readBlock / writeBlock (proto=5 -> 0x54, FIFO via +7, bounds & count checks).
        const std::uint8_t blkCmd = 0x99u;
        std::uint8_t blkOut[4] = {};
        std::uint8_t bigBlk[33] = {};
        assert(smb.readBlock(0x86u, &blkCmd, 1u, blkOut, 0u, &diag) == -EINVAL);
        assert(smb.readBlock(0x86u, &blkCmd, 1u, bigBlk, 33u, &diag) == -EINVAL);

        bus.ioSeq[0x0b00u] = {0x00u, 0x02u};
        bus.ioSeq[0x0b07u] = {0x11u, 0x22u, 0x33u, 0x44u};
        bus.ioSeqIdx.clear();
        assert(smb.readBlock(0x86u, &blkCmd, 1u, blkOut, 4u, &diag) == 0);
        assert(bus.io[0x0b02u] == 0x54u);
        assert(blkOut[0] == 0x11u && blkOut[1] == 0x22u && blkOut[2] == 0x33u && blkOut[3] == 0x44u);

        // Oversized block count from device rejected cleanly with -EMSGSIZE and zeroed buffer.
        bus.ioSeq[0x0b00u] = {0x00u, 0x02u};
        bus.ioSeq[0x0b05u] = {8u};
        bus.ioSeqIdx.clear();
        assert(smb.readBlock(0x86u, &blkCmd, 1u, blkOut, 4u, &diag) == -EMSGSIZE);
        assert(blkOut[0] == 0u && blkOut[3] == 0u);
        bus.ioSeq.erase(0x0b05u);

        const std::uint8_t wrBlk[4] = {0xdeu, 0xadu, 0xbeu, 0xefu};
        bus.ioSeq[0x0b00u] = {0x00u, 0x02u};
        bus.ioSeqIdx.clear();
        bus.ioLog.clear();
        assert(smb.writeBlock(0x86u, &blkCmd, 1u, wrBlk, 4u, &diag) == 0);
        std::vector<std::uint8_t> blkWrites;
        for (const auto &op : bus.ioLog) {
            if (op.write && op.port == 0x0b07u) blkWrites.push_back(static_cast<std::uint8_t>(op.value));
        }
        assert(blkWrites == std::vector<std::uint8_t>({0xdeu, 0xadu, 0xbeu, 0xefu}));

        // txRx: Send Byte (proto=1 -> 0x44), Receive Byte, and Word read via txRx.
        bus.ioSeq[0x0b00u] = {0x00u, 0x02u};
        bus.ioSeqIdx.clear();
        const std::uint8_t sendCmd = 0x55u;
        assert(smb.txRx(0xa0u, &sendCmd, 1u, nullptr, 0u, &diag) == 0);
        assert(bus.io[0x0b02u] == 0x44u && bus.io[0x0b03u] == 0x55u);

        bus.ioSeq[0x0b00u] = {0x00u, 0x02u};
        bus.ioSeqIdx.clear();
        bus.io[0x0b05u] = 0x99u;
        std::uint8_t rx1 = 0;
        assert(smb.txRx(0xa0u, nullptr, 0u, &rx1, 1u, &diag) == 0 && rx1 == 0x99u);
        assert(bus.io[0x0b02u] == 0x44u && bus.io[0x0b04u] == 0xa1u);

        assert(smb.resetController() == 0 && bus.io[0x0b00u] == 0x1eu);
    }

    // 9c. R9LiveTransportBundle wiring: zero-IO default, enableAmdFchSmb, autoDiscoverAmdFchSmb, ensureAmdFchSmb.
    {
        auto mockBus = std::make_shared<MockLowLevelBus>();

        // 1. Default config performs ZERO hardware I/O and leaves amdFchSmb null.
        const R9LiveTransportBundle defBundle = makeR9LiveTransportBundleFromBus(mockBus);
        assert(mockBus->pciLog.empty() && mockBus->memLog.empty() && mockBus->ioLog.empty());
        assert(!defBundle.hasAmdFchSmb && !defBundle.amdFchSmb && !defBundle.amdFchSmbConcrete);

        // 2. enableAmdFchSmb = true instantiates with ZERO hardware I/O.
        R9LiveTransportConfig enCfg;
        enCfg.enableAmdFchSmb = true;
        enCfg.amdFchSmbConfig.ioBase = 0x0c00u;
        const R9LiveTransportBundle enBundle = makeR9LiveTransportBundleFromBus(mockBus, enCfg);
        assert(mockBus->pciLog.empty());
        assert(enBundle.hasAmdFchSmb && enBundle.amdFchSmb && enBundle.amdFchSmbConcrete);
        assert(enBundle.amdFchSmbConcrete->config().ioBase == 0x0c00u);

        // 3. autoDiscoverAmdFchSmb = true on non-AMD bus does NOT fail bundle creation.
        mockBus->pci[MockLowLevelBus::pciKey(0u, 0x14u, 0u, 0x00u)] = 0x7f238086u;
        R9LiveTransportConfig autoCfg;
        autoCfg.autoDiscoverAmdFchSmb = true;
        const R9LiveTransportBundle intelBundle = makeR9LiveTransportBundleFromBus(mockBus, autoCfg);
        assert(intelBundle.hasLowLevel() && !intelBundle.hasAmdFchSmb && !intelBundle.amdFchSmb);

        // 4. autoDiscoverAmdFchSmb = true on AMD bus resolves ioBase and survives bundle destruction.
        mockBus->pci[MockLowLevelBus::pciKey(0u, 0x14u, 0u, 0x00u)] = 0x790b1022u;
        mockBus->mem[0xfed80300ULL] = 0x00001401ULL;
        std::shared_ptr<R8SmbusI2cTransport> detachedFch;
        {
            const R9LiveTransportBundle amdBundle = makeR9LiveTransportBundleFromBus(mockBus, autoCfg);
            assert(amdBundle.hasAmdFchSmb && amdBundle.amdFchSmb && amdBundle.amdFchSmbConcrete);
            assert(amdBundle.amdFchSmbConcrete->config().ioBase == 0x1400u);
            detachedFch = amdBundle.amdFchSmb;
        }
        assert(detachedFch->resetController() == 0 && mockBus->io[0x1400u] == 0x1eu);

        // 5. ensureAmdFchSmb(): fails cleanly on Intel, lazily attaches on AMD, idempotent, safe lifetime.
        R9LiveTransportBundle lazyBundle = makeR9LiveTransportBundleFromBus(mockBus);
        mockBus->pci[MockLowLevelBus::pciKey(0u, 0x14u, 0u, 0x00u)] = 0x7f238086u;
        int err = 0;
        assert(!ensureAmdFchSmb(lazyBundle, &err) && err == -ENODEV && !lazyBundle.hasAmdFchSmb);

        mockBus->pci[MockLowLevelBus::pciKey(0u, 0x14u, 0u, 0x00u)] = 0x790b1022u;
        mockBus->mem[0xfed80300ULL] = 0x00001601ULL;
        const std::size_t pciBefore = mockBus->pciLog.size();
        assert(ensureAmdFchSmb(lazyBundle, &err) && err == 0 && lazyBundle.hasAmdFchSmb);
        assert(lazyBundle.amdFchSmbConcrete->config().ioBase == 0x1600u);
        const std::size_t pciAfterFirst = mockBus->pciLog.size();
        assert(pciAfterFirst > pciBefore);
        // Second call is idempotent (zero additional PCI reads).
        assert(ensureAmdFchSmb(lazyBundle, &err) && err == 0);
        assert(mockBus->pciLog.size() == pciAfterFirst);

        std::shared_ptr<R8SmbusI2cTransport> detachedLazy = lazyBundle.amdFchSmb;
        lazyBundle = R9LiveTransportBundle{};
        assert(detachedLazy->resetController() == 0 && mockBus->io[0x1600u] == 0x1eu);
    }
}

// ===========================================================================
// Group 12: Infineon XDPE152C4 (R8Vrm152c @ 0xbe) & XDPE15284 (R8Vrm1528 @ 0xbc)
// ===========================================================================
void testVrm152cAndVrm1528() {
    // 12a. Live W790 golden telemetry vectors (SafeHardwareWrite vs FaithfulElfReplay)
    {
        MockVrmEnv env;
        env.setReg8(0xbeu, 0u, 0x20u, 0x17u); // Linear16 exp = -9 (1.953125 mV/LSB)
        env.setReg16(0xbeu, 0u, 0x8bu, 0x0446u); // 1094 -> 2136.71875 mV (bit 10 set: verifies NO & 0x3ff!)
        env.setReg16(0xbeu, 0u, 0x8cu, 0xfa05u); // 258.5 A
        env.setReg16(0xbeu, 0u, 0x96u, 0x0229u); // 553.0 W
        env.setReg16(0xbeu, 0u, 0x8du, 0x0033u); // 51.0 C
        env.setReg16(0xbeu, 0u, 0x88u, 0xd306u); // 12.09375 V -> 12093.75 mV (Safe) vs 12.09375 (Replay)
        env.setReg16(0xbeu, 0u, 0x89u, 0xe2fcu); // 47.75 A
        env.setReg16(0xbeu, 0u, 0x97u, 0x023bu); // 571.0 W

        env.setReg8(0xbcu, 0u, 0x20u, 0x21u); // Non-Linear16 VID mode -> safely defaults to exp=-9!
        env.setReg16(0xbcu, 1u, 0x8bu, 0x039au); // 922 -> 1800.78125 mV
        env.setReg16(0xbcu, 1u, 0x8cu, 0xba00u); // 1.0 A
        env.setReg16(0xbcu, 1u, 0x96u, 0xbb80u); // 1.75 W
        env.setReg16(0xbcu, 1u, 0x8du, 0x0024u); // 36.0 C
        env.setReg16(0xbcu, 1u, 0x88u, 0xd30au); // 12.15625 V -> 12156.25 mV (Safe) vs 12.15625 (Replay)
        env.setReg16(0xbcu, 1u, 0x89u, 0xa200u); // 0.125 A
        env.setReg16(0xbcu, 1u, 0x97u, 0xb380u); // 0.875 W

        R8Vrm152c v152c(&env, &env);
        assert(v152c.family() == R8VrmFamily::Vrm152c && v152c.address() == 0xbeu);
        assert(approxEqual(v152c.getVout(1u).scaledValue, 2136.71875));
        assert(v152c.voutExponent() == -9 && v152c.isVoutModeCalibrated());
        assert(approxEqual(v152c.getIout(1u).scaledValue, 258.5));
        assert(approxEqual(v152c.getPout(1u).scaledValue, 553.0));
        assert(approxEqual(v152c.getTemp(1u).scaledValue, 51.0));
        assert(approxEqual(v152c.getVin(1u).scaledValue, 12093.75));
        assert(approxEqual(v152c.getIin(1u).scaledValue, 47.75));
        assert(approxEqual(v152c.getPin(1u).scaledValue, 571.0));

        R8Vrm152c v152cRep(&env, &env, R8Vrm152c::DefaultAddress, R8ExecutionMode::FaithfulElfReplay);
        assert(approxEqual(v152cRep.getVin(1u).scaledValue, 12.09375));

        R8Vrm1528 v1528(&env, &env);
        assert(v1528.family() == R8VrmFamily::Vrm1528 && v1528.address() == 0xbcu);
        assert(approxEqual(v1528.getVout(2u).scaledValue, 1800.78125));
        assert(v1528.voutExponent() == -9);
        assert(approxEqual(v1528.getIout(2u).scaledValue, 1.0));
        assert(approxEqual(v1528.getPout(2u).scaledValue, 1.75));
        assert(approxEqual(v1528.getTemp(2u).scaledValue, 36.0));
        assert(approxEqual(v1528.getVin(2u).scaledValue, 12156.25));
        assert(approxEqual(v1528.getIin(2u).scaledValue, 0.125));
        assert(approxEqual(v1528.getPin(2u).scaledValue, 0.875));

        R8Vrm1528 v1528Rep(&env, &env, R8Vrm1528::DefaultAddress1528, R8ExecutionMode::FaithfulElfReplay);
        assert(approxEqual(v1528Rep.getVin(2u).scaledValue, 12.15625));

        for (bool stopped : env.ecStoppedAtOp) assert(stopped);
        assert(env.stopDepth == 0u && env.stopWrites == env.startWrites);
    }

    // 12b. Control methods (asusvrm parity): rd_vcore/wr_vcore (0xcd), offset (0x23),
    //      loadline (0x28 + 0xf2 20B patch), ocp (0x46 clamp <= 3071), dis_ocp1, vmin/vmax.
    {
        MockVrmEnv env;
        env.setReg8(0xbeu, 0u, 0x20u, 0x17u);
        env.setReg8(0xbcu, 0u, 0x20u, 0x17u);
        env.blocks[MockVrmEnv::key(0xbeu, 0u, 0xf2u)] = std::vector<std::uint8_t>(20u, 0x11u);
        env.blocks[MockVrmEnv::key(0xbeu, 1u, 0xf2u)] = std::vector<std::uint8_t>(20u, 0x22u);
        env.blocks[MockVrmEnv::key(0xbcu, 0u, 0xf2u)] = std::vector<std::uint8_t>(20u, 0x33u);

        R8Vrm152c v152c(&env, &env);
        R8Vrm1528 v1528(&env, &env);

        // VCore 0xcd MFR write/read round-trip: 1800 mV -> code 131; 0 -> disable override
        assert(v152c.writeVcore(1u, 1800).error == 0);
        auto vc1 = v152c.readVcore(1u);
        assert(vc1.error == 0 && vc1.rawValue == 131u && approxEqual(vc1.scaledValue, 1800.0));
        assert(v152c.writeVcore(1u, 0).error == 0);
        vc1 = v152c.readVcore(1u);
        assert(vc1.error == 0 && vc1.rawValue == 0u && approxEqual(vc1.scaledValue, 0.0));
        assert(v152c.writeVcore(1u, 450).error == -ERANGE);

        // vrm1528 FAON (rail 1: base 250, step 5) & EHV (rail 2: base 500, step 10)
        assert(v1528.writeVcore(1u, 1000).error == 0);
        auto vcFaon = v1528.readVcore(1u);
        assert(vcFaon.error == 0 && vcFaon.rawValue == 151u && approxEqual(vcFaon.scaledValue, 1000.0));
        assert(v1528.writeVcore(2u, 1800).error == 0);
        auto vcEhv = v1528.readVcore(2u);
        assert(vcEhv.error == 0 && vcEhv.rawValue == 131u && approxEqual(vcEhv.scaledValue, 1800.0));

        // Offset (0x23 signed Linear16)
        assert(v152c.writeOffset(1u, 50).error == 0);
        auto offPos = v152c.readOffset(1u);
        assert(offPos.error == 0 && std::fabs(offPos.scaledValue - 50.0) <= 1.0);
        assert(v152c.writeOffset(1u, -50).error == 0);
        auto offNeg = v152c.readOffset(1u);
        assert(offNeg.error == 0 && std::fabs(offNeg.scaledValue + 50.0) <= 1.0);

        // Loadline (0x28 CSWTCH.1581 table + 0xf2[10..13] patch!)
        static const std::uint16_t kExpectedVcoreLl[8] = {
            0xc88cu, 0xc86cu, 0xc85eu, 0xc84du, 0xc840u, 0xc82au, 0xc815u, 0xc800u
        };
        for (int lvl = 1; lvl <= 8; ++lvl) {
            assert(v152c.writeLoadline(1u, lvl).error == 0);
            assert(env.getReg16(0xbeu, 0u, 0x28u) == kExpectedVcoreLl[lvl - 1]);
            auto llRd = v152c.readLoadline(1u);
            assert(llRd.error == 0 && approxEqual(llRd.scaledValue, static_cast<double>(lvl)));
        }
        const auto &f2Vcore = env.blocks[MockVrmEnv::key(0xbeu, 0u, 0xf2u)];
        assert(f2Vcore[10] == 0x96u && f2Vcore[11] == 0xbdu && f2Vcore[12] == 0x5fu && f2Vcore[13] == 0x77u);
        assert(v152c.writeLoadline(1u, 9).error == -ERANGE);

        assert(v1528.writeLoadline(1u, 4).error == 0);
        assert(env.getReg16(0xbcu, 0u, 0x28u) == 0xc8f6u);
        const auto &f2Faon = env.blocks[MockVrmEnv::key(0xbcu, 0u, 0xf2u)];
        assert(f2Faon[10] == 0x60u && f2Faon[11] == 0x70u && f2Faon[12] == 0x60u && f2Faon[13] == 0xaau);
        assert(approxEqual(v1528.readLoadline(1u).scaledValue, 4.0));

        // OCP (0x46 clamp <= 3071) & dis_ocp1 (vrm152c 6 regs vs vrm1528 0x46 only)
        assert(v152c.writeOcp(1u, 4000.0).error == 0);
        assert(env.getReg16(0xbeu, 0u, 0x46u) == 3071u);
        assert(approxEqual(v152c.readOcp(1u).scaledValue, 3071.0));

        assert(v152c.disableOcp(0u).error == 0);
        assert(env.getReg16(0xbeu, 0u, 0x46u) == 0x0bffu);
        assert(env.getReg16(0xbeu, 0u, 0x4au) == 0x0bffu);
        assert(env.getReg8(0xbeu, 0u, 0x47u) == 0x3fu);
        assert(env.getReg16(0xbeu, 0u, 0x5bu) == 0x0bffu);
        assert(env.getReg16(0xbeu, 0u, 0x5du) == 0x0bffu);
        assert(env.getReg8(0xbeu, 0u, 0x5cu) == 0x3fu);

        assert(v1528.disableOcp(0u).error == 0);
        assert(env.getReg16(0xbcu, 0u, 0x46u) == 0x0bffu);
        assert(env.getReg16(0xbcu, 0u, 0x4au) == 0u); // vrm1528 only writes 0x46!

        // VMin (0x2b) / VMax (0x24) Linear16
        assert(v152c.writeVmin(1u, 500).error == 0);
        assert(v152c.writeVmax(1u, 2500).error == 0);
        assert(std::fabs(v152c.readVmin(1u).scaledValue - 500.0) <= 1.0);
        assert(std::fabs(v152c.readVmax(1u).scaledValue - 2500.0) <= 1.0);

        for (bool stopped : env.ecStoppedAtOp) assert(stopped);
        assert(env.stopDepth == 0u && env.stopWrites == env.startWrites);
    }
}

} // namespace

int main() {
    testSafeMmioWindow();
    testEcPortAndSmbusTransport();
    testNvlI2cMaster();
    testMbSmbTransport();
    testCheckVrmAndFactory();
    testVrm2308AndVrm3701();
    testVrm2825Vrm2901AndVrm1356();
    testDynamicFreqController();
    testBusVrmPanelActions();
    testVrm2206();
    testAmdFchSmbTransport();
    testVrm152cAndVrm1528();
    std::cout << "r8_bus_vrm core: 12 scenario groups passed\n";
    return 0;
}
