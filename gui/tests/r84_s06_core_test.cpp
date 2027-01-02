// SPDX-License-Identifier: GPL-2.0-only
#include "bounded_json.h"
#include "r84_s06_ddr5_mem.h"

#include <algorithm>
#include <array>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;

namespace {

unsigned gAssertions = 0u;

#define CHECK(expr)                                                          \
    do {                                                                     \
        if (!(expr)) {                                                       \
            std::cerr << "FAIL at line " << __LINE__ << ": " #expr << "\n";  \
            assert(expr);                                                    \
            std::abort();                                                    \
        }                                                                    \
        ++gAssertions;                                                       \
    } while (0)

bool approxEq(double a, double b, double eps = 1e-6) {
    return std::fabs(a - b) <= eps;
}

// ============================================================================
// Deterministic Mock Infrastructure (Zero Host Hardware, Zero Wall-Clock Sleep)
// ============================================================================

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls_;
        if (cancelAt_ > 0u && delayCalls_ >= cancelAt_) return -ECANCELED;
        now_ += us;
        return 0;
    }
    unsigned delayCalls() const { return delayCalls_; }
    void setCancelAt(unsigned n) { cancelAt_ = n; }
    void reset() { now_ = 0u; delayCalls_ = 0u; cancelAt_ = 0u; }

private:
    std::uint64_t now_ = 0u;
    unsigned delayCalls_ = 0u;
    unsigned cancelAt_ = 0u;
};

struct IoWriteRecord {
    std::uint16_t port;
    int width;
    std::uint32_t value;
};

struct MemWriteRecord {
    std::uint64_t phys;
    int width;
    std::uint64_t value;
};

struct MsrOpRecord {
    bool write;
    std::uint32_t reg;
    std::uint64_t value;
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    MockClock clk;
    std::map<std::uint64_t, std::uint64_t> mem;
    std::map<std::uint16_t, std::uint32_t> io;
    std::map<std::uint64_t, std::uint32_t> pci; // (bus<<24)|(dev<<19)|(fn<<16)|off
    std::map<std::uint32_t, std::uint64_t> msr;

    std::vector<IoWriteRecord> ioWrites;
    std::vector<MemWriteRecord> memWrites;
    std::vector<MsrOpRecord> msrOps;

    // Intel PCH SMBus simulator (for IntelPchSpd5118Transport)
    bool simulatePchSmbus = false;
    bool pchIsMmio = false;
    std::uint64_t pchBase = 0xEFA0u;
    std::uint8_t pchLastSa = 0u;
    std::uint8_t pchLastCmd = 0u;
    std::uint8_t pchLastD0 = 0u;
    std::uint8_t pchLastD1 = 0u;
    std::uint8_t pchLastCnt = 0u;
    std::map<std::uint8_t, std::uint8_t> pchDeviceRegs;

    // NVL SAGV / OCMB simulator
    bool simulateNvlSagv = false;
    std::uint64_t sagvMchbar = 0u;
    std::uint8_t sagvCurrentPoint = 0u;
    std::vector<std::uint8_t> sagvSwitchHistory;
    bool sagvForceBusyTimeout = false;
    unsigned sagvBusyPollsRemaining = 0u;

    bool msrForceBusyTimeout = false;
    bool msrForceBusyOnWriteOnly = false;
    unsigned msrBusyPollsRemaining = 0u;
    std::uint64_t msrReadPayload = 0u;
    bool msrLastWasWrite = false;

    int checkpoint() const override { return 0; }

    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        (void)width;
        if (simulatePchSmbus && !pchIsMmio && port >= pchBase && port < pchBase + 0x10u) {
            out = handlePchRead(static_cast<std::uint8_t>(port - pchBase));
            return 0;
        }
        const auto it = io.find(port);
        out = (it != io.end()) ? it->second : 0u;
        return 0;
    }

    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        ioWrites.push_back(IoWriteRecord{port, width, value});
        io[port] = value;
        if (simulatePchSmbus && !pchIsMmio && port >= pchBase && port < pchBase + 0x10u) {
            handlePchWrite(static_cast<std::uint8_t>(port - pchBase), static_cast<std::uint8_t>(value & 0xFFu));
        }
        return 0;
    }

    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0u; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }

    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        (void)width;
        if (simulatePchSmbus && pchIsMmio && phys >= pchBase && phys < pchBase + 0x10u) {
            out = handlePchRead(static_cast<std::uint8_t>(phys - pchBase));
            return 0;
        }
        if (simulateNvlSagv && phys == sagvMchbar + 0x5DA4u) {
            if (sagvForceBusyTimeout) {
                out = 0x80000022ULL;
                return 0;
            }
            if (sagvBusyPollsRemaining > 0u) {
                --sagvBusyPollsRemaining;
                out = 0x80000022ULL;
                return 0;
            }
            out = 0x00000022ULL;
            return 0;
        }
        if (simulateNvlSagv && phys == sagvMchbar + 0x5DA0u) {
            out = sagvCurrentPoint;
            return 0;
        }
        const auto it = mem.find(phys);
        out = (it != mem.end()) ? it->second : 0u;
        return 0;
    }

    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        memWrites.push_back(MemWriteRecord{phys, width, value});
        mem[phys] = value;
        if (simulatePchSmbus && pchIsMmio && phys >= pchBase && phys < pchBase + 0x10u) {
            handlePchWrite(static_cast<std::uint8_t>(phys - pchBase), static_cast<std::uint8_t>(value & 0xFFu));
        }
        if (simulateNvlSagv && phys == sagvMchbar + 0x5DA4u) {
            if ((value & 0xFFFFFFFFULL) == 0x80000122ULL) {
                sagvCurrentPoint = static_cast<std::uint8_t>(mem[sagvMchbar + 0x5DA0u] & 0xFFu);
                sagvSwitchHistory.push_back(sagvCurrentPoint);
            }
        }
        return 0;
    }

    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        (void)width;
        const std::uint64_t k = (static_cast<std::uint64_t>(bus) << 24u) |
                                (static_cast<std::uint64_t>(dev) << 19u) |
                                (static_cast<std::uint64_t>(fn) << 16u) | off;
        const auto it = pci.find(k);
        out = (it != pci.end()) ? it->second : 0u;
        return 0;
    }

    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return 0; }

    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        if (reg == 0x150u) {
            const bool stuck = msrForceBusyTimeout || (msrForceBusyOnWriteOnly && msrLastWasWrite);
            if (stuck) {
                out = (static_cast<std::uint64_t>(1u) << 63u);
                msrOps.push_back(MsrOpRecord{false, reg, out});
                return 0;
            }
            if (msrBusyPollsRemaining > 0u) {
                --msrBusyPollsRemaining;
                out = (static_cast<std::uint64_t>(1u) << 63u);
                msrOps.push_back(MsrOpRecord{false, reg, out});
                return 0;
            }
            out = msrReadPayload & 0x7FFFFFFFFFFFFFFFULL;
            msrOps.push_back(MsrOpRecord{false, reg, out});
            return 0;
        }
        const auto it = msr.find(reg);
        out = (it != msr.end()) ? it->second : 0u;
        msrOps.push_back(MsrOpRecord{false, reg, out});
        return 0;
    }

    int msrWrite(unsigned, std::uint32_t reg, std::uint64_t value) override {
        msrOps.push_back(MsrOpRecord{true, reg, value});
        msr[reg] = value;
        if (reg == 0x150u) {
            const std::uint32_t hi = static_cast<std::uint32_t>(value >> 32u);
            msrLastWasWrite = ((hi & 0xFFu) == 0x1Fu);
            if (msrLastWasWrite) {
                msrReadPayload = value & 0xFFFFFFFFULL;
            }
        }
        return 0;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { CpuIdReply r; return r; }
    R8Clock &clock() override { return clk; }

private:
    std::uint8_t handlePchRead(std::uint8_t off) const {
        if (off == 0x00u) return 0x02u; // INTR complete, not busy
        if (off == 0x05u) {
            const auto it = pchDeviceRegs.find(pchLastCmd);
            return (it != pchDeviceRegs.end()) ? it->second : 0u;
        }
        return 0u;
    }
    void handlePchWrite(std::uint8_t off, std::uint8_t val) {
        if (off == 0x04u) pchLastSa = val;
        else if (off == 0x03u) pchLastCmd = val;
        else if (off == 0x05u) pchLastD0 = val;
        else if (off == 0x06u) pchLastD1 = val;
        else if (off == 0x02u) {
            pchLastCnt = val;
            if (val == 0x50u) { // Process Call write
                pchDeviceRegs[pchLastCmd] = pchLastD0;
            }
        }
    }
};

class MockEc final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    std::vector<std::pair<std::uint16_t, std::uint8_t>> writes;
    int forceError = 0;

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        if (forceError != 0) return forceError;
        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | offset);
        const auto it = ram.find(k);
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        if (forceError != 0) return forceError;
        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | offset);
        ram[k] = value;
        writes.push_back(std::make_pair(k, value));
        return 0;
    }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0u; return -ENOTSUP; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return -ENOTSUP; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

struct SmbusOp {
    bool write;
    std::uint8_t addr;
    std::uint8_t cmd;
    std::uint8_t val;
};

class MockSmbus final : public R8SmbusI2cTransport {
public:
    std::set<std::uint8_t> presentAddrs;
    std::map<std::uint16_t, std::uint8_t> regs; // (addr<<8)|reg
    std::map<std::uint16_t, std::uint8_t> pmicAdcByMux; // (addr<<8)|mux -> R31
    std::vector<SmbusOp> ops;
    std::vector<std::uint8_t> lastBlockWritten;
    int forceErr = 0;

    void setReg(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) {
        presentAddrs.insert(addr);
        regs[static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | reg)] = val;
    }
    std::uint8_t getReg(std::uint8_t addr, std::uint8_t reg) const {
        const auto it = regs.find(static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | reg));
        return (it != regs.end()) ? it->second : 0u;
    }

    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *) override {
        return presentAddrs.count(address) ? R8BusProbeStatus::Hit : R8BusProbeStatus::Miss;
    }
    int readByte(std::uint8_t address, std::uint8_t command, std::uint8_t &out, R8BusStatus *) override {
        if (forceErr != 0) return forceErr;
        if (command == 0x31u) {
            const std::uint8_t mux = static_cast<std::uint8_t>(getReg(address, 0x30u) & 0xF8u);
            const auto it = pmicAdcByMux.find(
                static_cast<std::uint16_t>((static_cast<unsigned>(address) << 8u) | mux));
            if (it != pmicAdcByMux.end()) {
                out = it->second;
                ops.push_back(SmbusOp{false, address, command, out});
                return 0;
            }
        }
        out = getReg(address, command);
        ops.push_back(SmbusOp{false, address, command, out});
        return 0;
    }
    int writeByte(std::uint8_t address, std::uint8_t command, std::uint8_t value, R8BusStatus *) override {
        if (forceErr != 0) return forceErr;
        if (!presentAddrs.empty() && !presentAddrs.count(address)) return -ENXIO;
        regs[static_cast<std::uint16_t>((static_cast<unsigned>(address) << 8u) | command)] = value;
        ops.push_back(SmbusOp{true, address, command, value});
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override { out = 0u; return -ENOTSUP; }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override { return -ENOTSUP; }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *) override {
        if (forceErr != 0) return forceErr;
        lastBlockWritten.assign(data, data + dataLen);
        return 0;
    }
    int resetController() override { return 0; }
};

// Dedicated JESD82-511 DDR5 RCD SMBus state machine simulator
class MockRcdSmbus final : public R8SmbusI2cTransport {
public:
    std::set<std::uint8_t> presentRcds;
    std::map<std::uint32_t, std::uint8_t> mem; // (ch<<16)|(page<<8)|reg
    std::array<std::array<std::uint16_t, 8>, 2> dfeErrors;
    std::array<std::size_t, 2> dfeIdx;
    std::vector<SmbusOp> ops;

    // Framing parser state
    std::vector<std::pair<std::uint8_t, std::uint8_t>> curWriteFrame;
    std::uint8_t rdCh = 0u, rdPage = 0u, rdReg = 0u;
    std::array<std::uint8_t, 4> rdBuf;
    unsigned rdPhase = 0u;
    bool rw04NonZeroSeen = false;
    std::uint8_t lastRw04Written = 0u;
    bool h14MissingStopSeen = false;
    bool dfeFifoActive = false;

    MockRcdSmbus() : dfeIdx{{0u, 0u}}, rdBuf{{0u, 0u, 0u, 0u}} {
        dfeErrors[0].fill(0u);
        dfeErrors[1].fill(0u);
    }

    static std::uint32_t key(std::uint8_t ch, std::uint8_t page, std::uint8_t reg) {
        return (static_cast<std::uint32_t>(ch) << 16u) |
               (static_cast<std::uint32_t>(page) << 8u) | reg;
    }

    R8BusProbeStatus probeAddress(std::uint8_t addr, R8BusStatus *) override {
        return presentRcds.count(addr) ? R8BusProbeStatus::Hit : R8BusProbeStatus::Miss;
    }

    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *) override {
        ops.push_back(SmbusOp{true, addr, cmd, val});
        if (!presentRcds.count(addr)) return -ENXIO;

        // Read-setup frame: 0x80, 0x00, 0x00, 0x40
        if (cmd == 0x80u || cmd == 0x00u || cmd == 0x40u) {
            if (cmd == 0x80u) {
                curWriteFrame.clear();
                curWriteFrame.push_back(std::make_pair(cmd, val));
            } else {
                curWriteFrame.push_back(std::make_pair(cmd, val));
                if (cmd == 0x40u && curWriteFrame.size() == 4u) {
                    rdCh = curWriteFrame[1].second;
                    rdPage = curWriteFrame[2].second;
                    rdReg = curWriteFrame[3].second;
                    if (dfeFifoActive && rdPage == 2u && rdReg == 0x60u && rdCh < 2u) {
                        const std::uint16_t err = dfeErrors[rdCh][dfeIdx[rdCh] % 8u];
                        ++dfeIdx[rdCh];
                        rdBuf[0] = static_cast<std::uint8_t>(err & 0xFFu);
                        rdBuf[1] = static_cast<std::uint8_t>((err >> 8u) & 0xFFu);
                        rdBuf[2] = 0u;
                        rdBuf[3] = 0u;
                    } else {
                        for (unsigned k = 0; k < 4u; ++k) {
                            const auto it = mem.find(key(rdCh, rdPage, static_cast<std::uint8_t>(rdReg + k)));
                            rdBuf[k] = (it != mem.end()) ? it->second : 0u;
                        }
                    }
                    rdPhase = 0u;
                    curWriteFrame.clear();
                }
            }
            return 0;
        }

        // Write-DWORD frame: 0x8C, 0x0C x 6, 0x4C (MSB first!)
        if (cmd == 0x8Cu) {
            curWriteFrame.clear();
            curWriteFrame.push_back(std::make_pair(cmd, val));
            return 0;
        }
        if (cmd == 0x0Cu || cmd == 0x4Cu) {
            curWriteFrame.push_back(std::make_pair(cmd, val));
            if (curWriteFrame.size() == 8u) {
                if (cmd != 0x4Cu) {
                    h14MissingStopSeen = true;
                } else {
                    const std::uint8_t ch = curWriteFrame[1].second;
                    const std::uint8_t pg = curWriteFrame[2].second;
                    const std::uint8_t rg = curWriteFrame[3].second;
                    const std::uint8_t b3 = curWriteFrame[4].second;
                    const std::uint8_t b2 = curWriteFrame[5].second;
                    const std::uint8_t b1 = curWriteFrame[6].second;
                    const std::uint8_t b0 = curWriteFrame[7].second;
                    mem[key(ch, pg, rg)] = b0;
                    mem[key(ch, pg, static_cast<std::uint8_t>(rg + 1u))] = b1;
                    mem[key(ch, pg, static_cast<std::uint8_t>(rg + 2u))] = b2;
                    mem[key(ch, pg, static_cast<std::uint8_t>(rg + 3u))] = b3;
                    if (pg == 0u && rg == 0x04u) {
                        lastRw04Written = b0;
                        if (b0 != 0u) rw04NonZeroSeen = true;
                    }
                    if (pg == 0u && rg == 0x31u && (b0 & 0x04u) != 0u && ch < 2u) {
                        dfeIdx[ch] = 0u;
                    }
                }
                curWriteFrame.clear();
            }
            return 0;
        }
        return 0;
    }

    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *) override {
        if (!presentRcds.count(addr)) return -ENXIO;
        if (rdPhase == 0u) {
            out = 0x04u; // status/count header byte (discarded)
        } else if (rdPhase <= 4u) {
            // JESD82-511 MSB-first wire order: rdBuf[3], rdBuf[2], rdBuf[1], rdBuf[0]
            out = rdBuf[4u - rdPhase];
        } else {
            out = 0u;
        }
        ++rdPhase;
        ops.push_back(SmbusOp{false, addr, cmd, out});
        return 0;
    }

    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override { out = 0u; return -ENOTSUP; }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override { return -ENOTSUP; }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t, R8BusStatus *) override { return -ENOTSUP; }
    int resetController() override { return 0; }
};

class MockSpd5118 final : public R8Spd5118Transport {
public:
    MockClock clk;
    bool biosWpLocked = false;
    std::uint8_t mr11 = 0u;
    std::uint8_t hwLockedMr12 = 0u;
    std::uint8_t hwLockedMr13 = 0u;
    int corruptReadbackAtOffset = -1;
    std::array<std::uint8_t, 64> mr;
    std::array<std::uint8_t, 1024> nvm;
    std::vector<std::uint8_t> hubRegsWritten;
    unsigned nvmWriteCount = 0u;

    MockSpd5118() {
        mr.fill(0u);
        nvm.fill(0u);
    }

    int readHubReg(std::uint8_t, std::uint8_t reg, std::uint8_t &out) override {
        if (reg == 0x0Bu) { out = mr11; return 0; }
        if (reg == 0x0Cu) { out = static_cast<std::uint8_t>(mr[0x0Cu] | hwLockedMr12); return 0; }
        if (reg == 0x0Du) { out = static_cast<std::uint8_t>(mr[0x0Du] | hwLockedMr13); return 0; }
        out = (reg < 64u) ? mr[reg] : 0u;
        return 0;
    }

    int writeHubReg(std::uint8_t, std::uint8_t reg, std::uint8_t val) override {
        hubRegsWritten.push_back(reg);
        if (biosWpLocked) return 0; // BIOS WP ignores writes silently
        if (reg == 0x0Bu) { mr11 = val; return 0; }
        if (reg < 64u) mr[reg] = val;
        return 0;
    }

    int readNvmByte(std::uint8_t, std::uint8_t reg, std::uint8_t &out) override {
        const std::size_t off = static_cast<std::size_t>(mr11 & 0x07u) * 128u +
                                static_cast<std::size_t>(reg & 0x7Fu);
        out = (off < 1024u) ? nvm[off] : 0u;
        if (corruptReadbackAtOffset >= 0 && static_cast<int>(off) == corruptReadbackAtOffset) {
            out = static_cast<std::uint8_t>(out ^ 0xFFu);
        }
        return 0;
    }

    int writeNvmByte(std::uint8_t, std::uint8_t reg, std::uint8_t val) override {
        ++nvmWriteCount;
        const std::size_t off = static_cast<std::size_t>(mr11 & 0x07u) * 128u +
                                static_cast<std::size_t>(reg & 0x7Fu);
        if (off < 1024u) nvm[off] = val;
        return 0;
    }

    R8Clock &clock() override { return clk; }
};

Ddr5SpdImage makeValidDdr5SpdFixture(bool withXmp3, bool withExpo) {
    Ddr5SpdImage img;
    img.mrRegs[0] = 0x51u;
    img.mrRegs[1] = 0x18u;
    img.eeprom[0] = 0x30u;
    img.eeprom[1] = 0x11u;
    img.eeprom[2] = 0x12u; // DDR5
    img.eeprom[3] = 0x02u; // UDIMM
    img.eeprom[4] = 0x04u; // 16Gb monolithic
    img.eeprom[6] = 0x20u; // x8
    img.eeprom[20] = 0xA0u;
    img.eeprom[21] = 0x01u; // tCK min 416 ps
    img.eeprom[192] = 0x11u;
    img.eeprom[234] = 0x00u; // 1 rank
    img.eeprom[235] = 0x22u; // 2 subchannels, 32-bit
    if (withXmp3) {
        img.eeprom[0x280u] = 0x0Cu;
        img.eeprom[0x281u] = 0x4Au;
        img.eeprom[0x282u] = 0x30u; // XMP 3.0
        img.eeprom[0x283u] = 0x01u; // Profile 1 enabled
        img.eeprom[0x28Eu] = 'O';
        img.eeprom[0x28Fu] = 'C';
        img.eeprom[0x290u] = '1';
        // Profile 1 @ 0x2C0
        img.eeprom[0x2C0u] = 0x3Cu; // VPP 1.8V
        img.eeprom[0x2C1u] = 0x28u; // VDD 1.4V
        img.eeprom[0x2C2u] = 0x28u; // VDDQ 1.4V
        img.eeprom[0x2C5u] = 0x4Bu; // tCK != 0
        img.eeprom[0x2C6u] = 0x01u;
        // Profile 3 @ 0x340 + User Profile 1 @ 0x380 (only when !withExpo)
        if (!withExpo) {
            img.eeprom[0x283u] = 0x05u; // Profile 1 + Profile 3 enabled
            img.eeprom[0x340u] = 0x3Cu; // Non-zero XMP Profile 3 payload @ 0x340..0x37F
            img.eeprom[0x345u] = 0x4Cu; // tCK != 0
            img.eeprom[0x346u] = 0x01u;
            img.eeprom[0x380u] = 0x3Cu;
            img.eeprom[0x385u] = 0x50u;
            img.eeprom[0x386u] = 0x01u;
        }
        // User Profile 2 @ 0x3C0
        img.eeprom[0x3C0u] = 0x3Cu;
        img.eeprom[0x3C5u] = 0x55u;
        img.eeprom[0x3C6u] = 0x01u;
    }
    if (withExpo) {
        img.eeprom[0x340u] = 'E';
        img.eeprom[0x341u] = 'X';
        img.eeprom[0x342u] = 'P';
        img.eeprom[0x343u] = 'O';
        img.eeprom[0x344u] = 0x10u; // EXPO 1.0
        img.eeprom[0x345u] = 0x01u; // Profile 1 enabled
        img.eeprom[0x34Au] = 0x28u;
        img.eeprom[0x34Eu] = 0x4Bu; // tCK != 0
        img.eeprom[0x34Fu] = 0x01u;
    }
    return img;
}

// ============================================================================
// Group 1: 27-Class Inventory & All 7 MainWindow Dispatch Routes (H10, H13)
// ============================================================================
void testGroup1InventoryAndRouting() {
    const auto &inv = r84S06ClassInventory();
    CHECK(inv.size() == 27u);
    std::set<std::string> names;
    unsigned qthreads = 0u;
    unsigned qwidgets = 0u;
    for (std::size_t i = 0; i < inv.size(); ++i) {
        names.insert(inv[i].className);
        if (std::string(inv[i].qtBase) == "QThread") ++qthreads;
        else if (std::string(inv[i].qtBase) == "QWidget") ++qwidgets;
    }
    CHECK(names.size() == 27u);
    CHECK(qthreads == 11u);
    CHECK(qwidgets == 16u);
    CHECK(names.count("ddr5_spd") == 1u);
    CHECK(names.count("ui_ddr5_rcd_dumper_Thread") == 1u);
    CHECK(names.count("dimm_flex3_Reader_Thread") == 1u);
    CHECK(names.count("nvl_memtime") == 1u);
    CHECK(names.count("nvl_dram_tuners") == 1u);

    // H10: Storm/Shimada actionDDR5_PMIC vs actionDDR5_PMIC_2
    S06PlatformContext tr5;
    tr5.isAmd14a4 = true;
    tr5.pmicBus2Addrs = {0x90u, 0x92u};
    tr5.pmicBus1Addrs = {0x94u, 0x96u};

    const auto rReplay1 = resolveS06MainWindowRoute(tr5, "actionDDR5_PMIC", S06ExecutionPolicy::FaithfulElfReplay);
    CHECK(rReplay1.supported && rReplay1.disabledDimmTelemetry);
    CHECK(rReplay1.bus2DoubleProbeWitnessed);
    CHECK(rReplay1.windows.size() == 2u);
    CHECK(rReplay1.windows[0].probedAddrs == tr5.pmicBus2Addrs);
    CHECK(rReplay1.windows[1].probedAddrs == tr5.pmicBus2Addrs); // H10: probed bus 2 twice!

    const auto rReplay2 = resolveS06MainWindowRoute(tr5, "actionDDR5_PMIC_2", S06ExecutionPolicy::FaithfulElfReplay);
    CHECK(rReplay2.supported && !rReplay2.bus2DoubleProbeWitnessed);
    CHECK(rReplay2.windows[1].probedAddrs == tr5.pmicBus1Addrs);

    const auto rSafe1 = resolveS06MainWindowRoute(tr5, "actionDDR5_PMIC", S06ExecutionPolicy::SafeHardwareWrite);
    CHECK(rSafe1.supported && !rSafe1.bus2DoubleProbeWitnessed);
    CHECK(rSafe1.windows.size() == 2u);
    CHECK(rSafe1.windows[0].windowTitle == "DDR5 PMIC ABCD");
    CHECK(rSafe1.windows[1].windowTitle == "DDR5 PMIC EFGH");
    CHECK(rSafe1.windows[0].probedAddrs == tr5.pmicBus2Addrs);
    CHECK(rSafe1.windows[1].probedAddrs == tr5.pmicBus1Addrs);

    // H13: actionDDR5_CKD -> ui_ddr5_ckd WA leak vs ui_ddr5_rcd
    S06PlatformContext ckdCtx;
    ckdCtx.isNvl = true;
    ckdCtx.ckdAddrs = {0xB0u, 0xB2u};
    const auto ckdReplay = resolveS06MainWindowRoute(ckdCtx, "actionDDR5_CKD", S06ExecutionPolicy::FaithfulElfReplay);
    CHECK(ckdReplay.supported && ckdReplay.ckdWidgetLeakWitnessed);
    CHECK(!ckdReplay.windows[0].waDeleteOnClose && !ckdReplay.windows[0].waQuitOnCloseFalse);

    const auto ckdSafe = resolveS06MainWindowRoute(ckdCtx, "actionDDR5_CKD", S06ExecutionPolicy::SafeHardwareWrite);
    CHECK(ckdSafe.supported && !ckdSafe.ckdWidgetLeakWitnessed);
    CHECK(ckdSafe.windows[0].waDeleteOnClose && ckdSafe.windows[0].waQuitOnCloseFalse);

    S06PlatformContext rcdCtx;
    rcdCtx.isShimada = true;
    rcdCtx.rcdBus2Addrs = {0xB0u};
    const auto rcdRoute = resolveS06MainWindowRoute(rcdCtx, "actionDDR5_CKD", S06ExecutionPolicy::SafeHardwareWrite);
    CHECK(rcdRoute.supported && rcdRoute.windows[0].className == "ui_ddr5_rcd");

    // actionDDR5_SPD: rejects GNR-SP explicitly, accepts NVL+DDR5
    S06PlatformContext gnrCtx;
    gnrCtx.isGnrSp = true;
    gnrCtx.isDdr5 = true;
    CHECK(!resolveS06MainWindowRoute(gnrCtx, "actionDDR5_SPD").supported);
    CHECK(resolveS06MainWindowRoute(gnrCtx, "actionMemory_Timings").windows[0].className == "gnr_memtime");
    CHECK(resolveS06MainWindowRoute(gnrCtx, "actionCommon_DRAM_Tuners").windows[0].className == "gnr_dram_tuners");

    S06PlatformContext nvlCtx;
    nvlCtx.isNvl = true;
    nvlCtx.isDdr5 = true;
    CHECK(resolveS06MainWindowRoute(nvlCtx, "actionDDR5_SPD").windows[0].className == "ddr5_spd");
    CHECK(resolveS06MainWindowRoute(nvlCtx, "actionDIMM_Flex").windows[0].className == "dimm_flex3");
    CHECK(resolveS06MainWindowRoute(nvlCtx, "actionMemory_Timings").windows[0].className == "nvl_memtime");
    CHECK(resolveS06MainWindowRoute(nvlCtx, "actionCommon_DRAM_Tuners").windows[0].className == "nvl_dram_tuners");

    // actionDIMM_Flex fallback hazard on unsupported platform
    S06PlatformContext unknownCtx;
    unknownCtx.isDdr5 = false;
    const auto flexReplay = resolveS06MainWindowRoute(unknownCtx, "actionDIMM_Flex", S06ExecutionPolicy::FaithfulElfReplay);
    CHECK(flexReplay.supported && flexReplay.dimmFlexUncheckedFallthrough && flexReplay.windows[0].className == "dimm_flex");
    const auto flexSafe = resolveS06MainWindowRoute(unknownCtx, "actionDIMM_Flex", S06ExecutionPolicy::SafeHardwareWrite);
    CHECK(!flexSafe.supported);
}

// ============================================================================
// Group 2: DDR5 SPD (0x450, Process-Call 0x50, H02, H03, H04, H05, H18, R8 #5)
// ============================================================================
void testGroup2Ddr5Spd() {
    // 0x450 (1,104B) framed container codec
    Ddr5SpdImage src = makeValidDdr5SpdFixture(true, false);
    std::vector<std::uint8_t> encoded;
    CHECK(encodeDdr5SpdBin(src, encoded) == 0);
    CHECK(encoded.size() == 0x450u);

    Ddr5SpdImage decoded;
    CHECK(decodeDdr5SpdBin(encoded, decoded) == 0);
    CHECK(decoded.mrRegs == src.mrRegs && decoded.eeprom == src.eeprom);

    // Reject wrong sizes (1024, 1103, 1105) and bad length headers
    std::vector<std::uint8_t> bad1024(1024u, 0u);
    std::vector<std::uint8_t> bad1103(1103u, 0u);
    std::vector<std::uint8_t> bad1105(1105u, 0u);
    CHECK(decodeDdr5SpdBin(bad1024, decoded) == -EINVAL);
    CHECK(decodeDdr5SpdBin(bad1103, decoded) == -EINVAL);
    CHECK(decodeDdr5SpdBin(bad1105, decoded) == -EINVAL);
    std::vector<std::uint8_t> badHdr = encoded;
    badHdr[0] = 63u;
    CHECK(decodeDdr5SpdBin(badHdr, decoded) == -EINVAL);

    // Paging & PMIC pair helpers
    CHECK(spd5118PageForOffset(0x000u) == 0 && spd5118RegForOffset(0x000u) == 0x80);
    CHECK(spd5118PageForOffset(0x07Fu) == 0 && spd5118RegForOffset(0x07Fu) == 0xFF);
    CHECK(spd5118PageForOffset(0x3FFu) == 7 && spd5118RegForOffset(0x3FFu) == 0xFF);
    CHECK(spd5118PageForOffset(0x400u) == -1 && spd5118RegForOffset(0x400u) == -1);
    CHECK(dramPmicPairAddress(0xA0u) == 0x90u && dramPmicPairAddress(0xAEu) == 0x9Eu);
    CHECK(dramPmicPairAddress(0xA1u) == 0u && dramPmicPairAddress(0x90u) == 0u);

    // Intel PCH Process-Call (0x50, HST_SA = addr + 1) in I/O and MMIO modes
    {
        MockLowLevelBus ioBus;
        ioBus.simulatePchSmbus = true;
        ioBus.pchIsMmio = false;
        ioBus.pchBase = 0xEFA0u;
        IntelPchSmbusConfig cfg;
        cfg.isMmio = false;
        cfg.baseAddress = 0xEFA0u;
        IntelPchSpd5118Transport pch(ioBus, cfg);
        CHECK(pch.writeHubReg(0xA0u, 0x0Bu, 0x03u) == 0);
        CHECK(ioBus.pchLastSa == 0xA1u);  // addr + 1!
        CHECK(ioBus.pchLastCnt == 0x50u); // Process Call!
        CHECK(ioBus.pchLastD1 == 0x00u);
        std::uint8_t rb = 0u;
        CHECK(pch.readHubReg(0xA0u, 0x0Bu, rb) == 0 && rb == 0x03u);
    }
    {
        MockLowLevelBus mmioBus;
        mmioBus.simulatePchSmbus = true;
        mmioBus.pchIsMmio = true;
        mmioBus.pchBase = 0xFE010000ULL;
        IntelPchSmbusConfig cfg;
        cfg.isMmio = true;
        cfg.baseAddress = 0xFE010000ULL;
        IntelPchSpd5118Transport pch(mmioBus, cfg);
        CHECK(pch.writeNvmByte(0xA2u, 0x80u, 0x5Au) == 0);
        CHECK(mmioBus.pchLastSa == 0xA3u && mmioBus.pchLastCnt == 0x50u);
        std::uint8_t rb = 0u;
        CHECK(pch.readNvmByte(0xA2u, 0x80u, rb) == 0 && rb == 0x5Au);
    }

    // AMD SPD5118 one-time EC mux release EC[0, 0x40] = 0
    {
        MockSmbus smb;
        MockClock clk;
        MockEc ec;
        smb.setReg(0xA0u, 0x0Bu, 0x02u);
        AmdSpd5118Transport amd(smb, clk, &ec, true);
        std::uint8_t v = 0u;
        CHECK(amd.readHubReg(0xA0u, 0x0Bu, v) == 0 && v == 0x02u);
        CHECK(amd.ecMuxReleased() && ec.writes.size() == 1u && ec.writes[0].first == 0x0040u);
        CHECK(amd.readHubReg(0xA0u, 0x0Bu, v) == 0 && ec.writes.size() == 1u); // one-time only
    }

    // R8 Delta #5: SMB_WR_I2C_WRITE (max 255B)
    {
        MockSmbus smb;
        std::vector<std::uint8_t> emptyVec;
        std::vector<std::uint8_t> okVec(255u, 0xABu);
        std::vector<std::uint8_t> tooBig(256u, 0xABu);
        CHECK(mbSmbWriteI2cBlock255(smb, 0x20u, 0x10u, emptyVec) == -EINVAL);
        CHECK(mbSmbWriteI2cBlock255(smb, 0x20u, 0x10u, tooBig) == -EINVAL);
        CHECK(mbSmbWriteI2cBlock255(smb, 0x20u, 0x10u, okVec) == 0 && smb.lastBlockWritten.size() == 255u);
    }

    // H05: is_spdwr_en when MR11 == 3 on entry
    {
        MockSpd5118 spd;
        spd.mr11 = 3u;
        bool enReplay = true;
        CHECK(checkSpd5118WriteEnabled(spd, 0xA0u, S06ExecutionPolicy::FaithfulElfReplay, enReplay) == 0);
        CHECK(!enReplay); // H05 false negative!

        spd.mr11 = 3u;
        bool enSafe = false;
        CHECK(checkSpd5118WriteEnabled(spd, 0xA0u, S06ExecutionPolicy::SafeHardwareWrite, enSafe) == 0);
        CHECK(enSafe);
        CHECK(spd.mr11 == 3u); // Restored!
    }

    // H02 & Confirmation Gate: BIOS WP locked & unconfirmed write
    {
        MockSpd5118 spd;
        spd.biosWpLocked = true;
        SpdWriteOptions unconfirmed;
        unconfirmed.policy = S06ExecutionPolicy::SafeHardwareWrite;
        unconfirmed.confirmWrite = false;
        const auto rUnconf = writeDdr5SpdImage(spd, 0xA0u, src, unconfirmed);
        CHECK(rUnconf.error == -EPERM && spd.nvmWriteCount == 0u && spd.hubRegsWritten.empty());

        SpdWriteOptions confirmedLocked;
        confirmedLocked.policy = S06ExecutionPolicy::SafeHardwareWrite;
        confirmedLocked.confirmWrite = true;
        const auto rLocked = writeDdr5SpdImage(spd, 0xA0u, src, confirmedLocked);
        CHECK(rLocked.error == -EACCES && !rLocked.biosWriteEnabled);
        CHECK(spd.nvmWriteCount == 0u); // Defeated H02 fall-through!

        SpdWriteOptions replayLocked;
        replayLocked.policy = S06ExecutionPolicy::FaithfulElfReplay;
        replayLocked.confirmWrite = true;
        const auto rReplay = writeDdr5SpdImage(spd, 0xA0u, src, replayLocked);
        CHECK(rReplay.biosLockFallthroughWitnessed && rReplay.hubMrRegsBlasted == 62u);
        CHECK(spd.nvmWriteCount == 1024u && spd.clk.nowUs() == 0u); // Witnesses H02 + H03!
    }

    // H03: SafeHardwareWrite refuses blind MR0..63 blast, enforces tWR=5000us, skips locked blocks, readback-verifies
    {
        MockSpd5118 spd;
        spd.hwLockedMr12 = 0x03u; // Blocks 0 and 1 (128 bytes) hardware locked
        SpdWriteOptions opts;
        opts.policy = S06ExecutionPolicy::SafeHardwareWrite;
        opts.confirmWrite = true;
        opts.isAsusJumperBoard = true;
        opts.writeProtectCriticalParts = true;
        opts.eepromTwrUs = 5000u;

        const auto rep = writeDdr5SpdImage(spd, 0xA0u, src, opts);
        CHECK(rep.error == 0);
        CHECK(rep.anyBlockLocked && rep.lockedBlockMask == 0x0003u);
        CHECK(rep.hubMrRegsBlasted == 0u);
        CHECK(rep.bytesSkippedLocked == 128u);
        CHECK(rep.bytesWritten == 896u);
        CHECK(spd.clk.nowUs() == 896ULL * 5000ULL);
        // Verify ZERO writes to MR registers outside {0x0B, 0x0C, 0x0D}!
        for (std::size_t i = 0; i < spd.hubRegsWritten.size(); ++i) {
            const std::uint8_t r = spd.hubRegsWritten[i];
            CHECK(r == 0x0Bu || r == 0x0Cu || r == 0x0Du);
        }
        // Verify critical WP re-lock applied
        CHECK(spd.mr[0x0Cu] == 0xFFu && (spd.mr[0x0Du] & 0x03u) == 0x03u);

        // Fault injection: readback mismatch at page 2 (offset 0x105) aborts with -EIO
        // AND restores MR11=0 and original MR12/MR13 write-protect locks (D10-R10-06).
        MockSpd5118 badSpd;
        badSpd.mr[0x0Cu] = 0xAAu;
        badSpd.mr[0x0Du] = 0x55u;
        badSpd.corruptReadbackAtOffset = 0x105;
        const auto badRep = writeDdr5SpdImage(badSpd, 0xA0u, src, opts);
        CHECK(badRep.error == -EIO && badRep.readbackMismatchOffset == 0x105);
        CHECK(badSpd.mr11 == 0u);
        CHECK(badSpd.mr[0x0Cu] == 0xAAu && badSpd.mr[0x0Du] == 0x55u);

        // Fault injection: mid-loop delay cancellation on page 2 also restores MR11=0 & MR12/MR13.
        MockSpd5118 cancelSpd;
        cancelSpd.mr[0x0Cu] = 0xF0u;
        cancelSpd.mr[0x0Du] = 0x03u;
        cancelSpd.clk.setCancelAt(260u); // trips inside page 2 (offset >= 256)
        const auto cancelRep = writeDdr5SpdImage(cancelSpd, 0xA0u, src, opts);
        CHECK(cancelRep.error == -ECANCELED);
        CHECK(cancelSpd.mr11 == 0u);
        CHECK(cancelSpd.mr[0x0Cu] == 0xF0u && cancelSpd.mr[0x0Du] == 0x03u);
    }

    // H04: CRC-16/XMODEM (EXPO clobber of XMP User 1 + Save Base CRC + XMP 3.0 CRCs)
    {
        Ddr5SpdImage xmpImg = makeValidDdr5SpdFixture(true, false);
        updateDdr5SpdCrcs(xmpImg, S06ExecutionPolicy::SafeHardwareWrite, /*forWrite=*/false);
        const std::vector<std::uint8_t> vec(xmpImg.eeprom.begin(), xmpImg.eeprom.end());
        const SpdSnapshot snap = decodeSpd(vec);
        CHECK(snap.error == 0 && snap.crcValid);
        CHECK(snap.xmp.present && snap.xmp.crc.valid);
        CHECK(snap.xmp.profiles.size() == 3u && snap.xmp.profiles[0].crc.valid);
        CHECK(snap.xmp.userProfiles.size() == 2u && snap.xmp.userProfiles[0].crc.valid);
        CHECK(snap.xmp.userProfiles[1].crc.valid);

        // Contrast FaithfulElfReplay on Save: clobbers XMP User 1 CRC & leaves Base CRC stale!
        Ddr5SpdImage replayImg = makeValidDdr5SpdFixture(true, false);
        updateDdr5SpdCrcs(replayImg, S06ExecutionPolicy::FaithfulElfReplay, /*forWrite=*/false);
        CHECK(replayImg.eeprom[0x1FEu] == 0u && replayImg.eeprom[0x1FFu] == 0u); // Stale Base CRC!
        const std::uint16_t clobbered = static_cast<std::uint16_t>(
            replayImg.eeprom[0x3BEu] | (static_cast<unsigned>(replayImg.eeprom[0x3BFu]) << 8u));
        const std::uint16_t trueUser1 = spdCrc16(&replayImg.eeprom[0x380u], 62u);
        CHECK(clobbered != trueUser1); // H04 clobber witnessed!

        // EXPO DIMM CRC recomputation
        Ddr5SpdImage expoImg = makeValidDdr5SpdFixture(false, true);
        updateDdr5SpdCrcs(expoImg, S06ExecutionPolicy::SafeHardwareWrite, /*forWrite=*/false);
        const std::vector<std::uint8_t> expoVec(expoImg.eeprom.begin(), expoImg.eeprom.end());
        const SpdSnapshot expoSnap = decodeSpd(expoVec);
        CHECK(expoSnap.error == 0 && expoSnap.crcValid && expoSnap.expo.present && expoSnap.expo.crc.valid);

        // EXPO 1.1 (revision 0x11) DIMM CRC recomputation & decode parity
        Ddr5SpdImage expo11Img = makeValidDdr5SpdFixture(false, true);
        expo11Img.eeprom[0x344u] = 0x11u; // EXPO 1.1
        updateDdr5SpdCrcs(expo11Img, S06ExecutionPolicy::SafeHardwareWrite, /*forWrite=*/false);
        const std::vector<std::uint8_t> expo11Vec(expo11Img.eeprom.begin(), expo11Img.eeprom.end());
        const SpdSnapshot expo11Snap = decodeSpd(expo11Vec);
        CHECK(expo11Snap.error == 0 && expo11Snap.crcValid);
        CHECK(expo11Snap.expo.present && expo11Snap.expo.crc.valid && expo11Snap.expo.error == 0);
        CHECK(expo11Snap.expo.revision == 0x11u && expo11Snap.expo.profiles.size() == 2u);
        CHECK(expo11Snap.expo.profiles[0].enabled && expo11Snap.expo.profiles[0].values.size() == 13u);
        CHECK(expo11Snap.expo.profiles[0].values[0].value == expoSnap.expo.profiles[0].values[0].value);
        CHECK(expo11Snap.expo.profiles[0].values[3].value == expoSnap.expo.profiles[0].values[3].value);
        CHECK(expo11Snap.expo.profiles[0].storedEnhancedTimings.size() == 8u);

        // Unsupported EXPO revision (0x12) remains strictly rejected with -ENOTSUP
        Ddr5SpdImage expoBadRev = makeValidDdr5SpdFixture(false, true);
        expoBadRev.eeprom[0x344u] = 0x12u;
        updateDdr5SpdCrcs(expoBadRev, S06ExecutionPolicy::SafeHardwareWrite, /*forWrite=*/false);
        const std::vector<std::uint8_t> expoBadVec(expoBadRev.eeprom.begin(), expoBadRev.eeprom.end());
        const SpdSnapshot expoBadSnap = decodeSpd(expoBadVec);
        CHECK(expoBadSnap.error == 0 && expoBadSnap.crcValid);
        CHECK(expoBadSnap.expo.present && expoBadSnap.expo.crc.valid && expoBadSnap.expo.error == -ENOTSUP);
        CHECK(expoBadSnap.expo.profiles.empty());
    }

    // H18: XMP profile name ';'->'j' and '`'->'\'' quirk
    {
        const std::uint8_t rawName[] = {'A', ';', 'B', '`', 'C', 0x00u};
        CHECK(decodeXmpProfileName(rawName, sizeof(rawName), S06ExecutionPolicy::FaithfulElfReplay) == "AjB'C");
        CHECK(decodeXmpProfileName(rawName, sizeof(rawName), S06ExecutionPolicy::SafeHardwareWrite) == "A;B`C");
    }

    // Ddr5SpdSession ("Load File First!" guard + 98% vs 100% progress)
    {
        Ddr5SpdSession sess(S06ExecutionPolicy::SafeHardwareWrite);
        std::vector<std::uint8_t> out;
        CHECK(sess.saveCurrentBytes(out) == -ENOENT);
        MockSpd5118 spd;
        spd.nvm = src.eeprom;
        spd.mr = src.mrRegs;
        SpdReadReport rSafe;
        CHECK(sess.readFromTarget(spd, 0xA0u, &rSafe) == 0 && rSafe.progressPercent == 100u);
        CHECK(sess.saveCurrentBytes(out) == 0 && out.size() == 0x450u);

        Ddr5SpdSession replaySess(S06ExecutionPolicy::FaithfulElfReplay);
        SpdReadReport rRep;
        CHECK(replaySess.readFromTarget(spd, 0xA0u, &rRep) == 0 && rRep.progressPercent == 98u);
    }
}

// ============================================================================
// Group 3: DDR5 PMIC & EC_PMIC2 (H06, H07, H08, H09, H11, H12)
// ============================================================================
void testGroup3PmicAndEcPmic2() {
    // All 5 Vendor IDs + Unknown (D10-R10-01: exact JEDEC JEP106 & ELF check_vendor IDs 1..5)
    static_assert(static_cast<unsigned>(PmicVendor::Renesas) == 1u, "Renesas ID");
    static_assert(static_cast<unsigned>(PmicVendor::Anpec) == 2u, "Anpec ID");
    static_assert(static_cast<unsigned>(PmicVendor::Richtek) == 3u, "Richtek ID");
    static_assert(static_cast<unsigned>(PmicVendor::Gmt) == 4u, "GMT ID");
    static_assert(static_cast<unsigned>(PmicVendor::Mps) == 5u, "MPS ID");
    CHECK(decodePmicVendor(0x80u, 0xB3u) == PmicVendor::Renesas);
    CHECK(std::string(pmicVendorName(PmicVendor::Renesas, S06ExecutionPolicy::FaithfulElfReplay)) == "Renasas");
    CHECK(std::string(pmicVendorName(PmicVendor::Renesas, S06ExecutionPolicy::SafeHardwareWrite)) == "Renesas");
    CHECK(decodePmicVendor(0x0Bu, 0x10u) == PmicVendor::Anpec);
    CHECK(std::string(pmicVendorName(PmicVendor::Anpec)) == "Anpec");
    CHECK(decodePmicVendor(0x8Au, 0x8Cu) == PmicVendor::Richtek);
    CHECK(std::string(pmicVendorName(PmicVendor::Richtek)) == "Richtek");
    CHECK(decodePmicVendor(0x0Du, 0x85u) == PmicVendor::Gmt);
    CHECK(std::string(pmicVendorName(PmicVendor::Gmt)) == "GMT");
    CHECK(decodePmicVendor(0x0Bu, 0x2Au) == PmicVendor::Mps);
    CHECK(std::string(pmicVendorName(PmicVendor::Mps)) == "MPS");
    CHECK(decodePmicVendor(0x00u, 0x00u) == PmicVendor::Unknown);

    // PMIC settings, telemetry, and H06 (sum_current R1A->R1B clobber)
    MockSmbus smb;
    smb.setReg(0x90u, 0x3Cu, 0x0Bu);
    smb.setReg(0x90u, 0x3Du, 0x10u); // Anpec (JEP106 Bank 12, ID 0x10)
    smb.setReg(0x90u, 0x2Fu, 0x04u); // Programmable mode (R2F[2] == 1)
    smb.setReg(0x90u, 0x2Bu, 0x6Au); // V18=1800(1<<6=0x40), SWA10mV(0x20), SWB10mV(0x08), V10=1000(1<<1=0x02) -> 0x6A
    smb.setReg(0x90u, 0x21u, 0x65u); // code=50 (0x32<<1=0x64) + bit0=1 -> 800 + 50*10 = 1300 mV
    smb.setReg(0x90u, 0x25u, 0x64u); // 1300 mV
    smb.setReg(0x90u, 0x27u, 0x79u); // code=60 (0x3C<<1=0x78) + bit0=1 -> 1500 + 60*5 = 1800 mV
    smb.setReg(0x90u, 0x29u, 0x20u); // FSW_A = 1250 kHz (2<<4)
    smb.setReg(0x90u, 0x2Au, 0x31u); // FSW_B = 1500 kHz (3<<4), FSW_C = 1000 kHz (1)
    smb.setReg(0x90u, 0x1Au, 0xAAu);
    smb.setReg(0x90u, 0x1Bu, 0x54u);
    smb.setReg(0x90u, 0x0Cu, 0x10u); // 2.0 A
    smb.setReg(0x90u, 0x0Eu, 0x0Cu); // 1.5 A
    smb.setReg(0x90u, 0x0Fu, 0x04u); // 0.5 A
    smb.setReg(0x90u, 0x33u, 0x60u); // 105C (3<<5)
    smb.pmicAdcByMux[(0x90u << 8u) | 0xA8u] = 71u;  // 4970 mV
    smb.pmicAdcByMux[(0x90u << 8u) | 0xC0u] = 120u; // 1800 mV
    smb.pmicAdcByMux[(0x90u << 8u) | 0xC8u] = 67u;  // 1005 mV
    smb.pmicAdcByMux[(0x90u << 8u) | 0x80u] = 87u;  // 1305 mV
    smb.pmicAdcByMux[(0x90u << 8u) | 0x90u] = 86u;  // 1290 mV
    smb.pmicAdcByMux[(0x90u << 8u) | 0x98u] = 120u; // 1800 mV

    PmicSettings set;
    CHECK(readPmicSettings(smb, 0x90u, set) == 0);
    CHECK(set.vendor == PmicVendor::Anpec && !set.secureMode);
    CHECK(set.swaStepMv == 10u && set.swbStepMv == 10u);
    CHECK(set.swaMv == 1300u && set.swbMv == 1300u && set.swcMv == 1800u);
    CHECK(set.v18Mv == 1800u && set.v10Mv == 1000u);
    CHECK(set.fswAKhz == 1250u && set.fswBKhz == 1500u && set.fswCKhz == 1000u);

    // Safe telemetry: R1B must NOT be clobbered with R1A (0xAA)!
    // JEDEC PMIC5000 R1B[1]: sum_current(false) SETS bit 1 (individual rail), then clears bit 6 -> (0x54 | 0x02) & ~0x40 = 0x16.
    PmicTelemetry telSafe;
    CHECK(readPmicTelemetry(smb, 0x90u, S06ExecutionPolicy::SafeHardwareWrite, telSafe) == 0);
    CHECK(!telSafe.sumCurrentClobberWitnessed);
    CHECK(telSafe.vinBulkMv == 4970u && telSafe.v18Mv == 1800u && telSafe.v10Mv == 1005u);
    CHECK(telSafe.swaMv == 1305u && telSafe.swbMv == 1290u && telSafe.swcMv == 1800u);
    CHECK(telSafe.tempLabel == "105C");
    CHECK(approxEq(telSafe.swaCurrentA, 2.0) && approxEq(telSafe.swbCurrentA, 1.5) && approxEq(telSafe.swcCurrentA, 0.5));
    CHECK(smb.getReg(0x90u, 0x1Bu) == 0x16u); // 0x54 with bit 1 set & bit 6 cleared -- NOT 0xAA!

    // Explicit adcSettleMs = 0u (fast mock path) decodes all 6 rails cleanly.
    smb.setReg(0x90u, 0x1Bu, 0x54u);
    PmicTelemetry telZero;
    CHECK(readPmicTelemetry(smb, 0x90u, S06ExecutionPolicy::SafeHardwareWrite, telZero, 0u) == 0);
    CHECK(telZero.vinBulkMv == 4970u && telZero.v18Mv == 1800u && telZero.v10Mv == 1005u);
    CHECK(telZero.swaMv == 1305u && telZero.swbMv == 1290u && telZero.swcMv == 1800u);
    CHECK(approxEq(telZero.swaCurrentA, 2.0) && approxEq(telZero.swbCurrentA, 1.5) && approxEq(telZero.swcCurrentA, 0.5));
    CHECK(telZero.tempLabel == "105C" && smb.getReg(0x90u, 0x1Bu) == 0x16u);

    // Non-zero adcSettleMs = 1u (JEDEC PMIC5000 ADC conversion settle path: 2x on ch 0, 1x on ch 1..5).
    smb.setReg(0x90u, 0x1Bu, 0x54u);
    PmicTelemetry telSettle;
    CHECK(readPmicTelemetry(smb, 0x90u, S06ExecutionPolicy::SafeHardwareWrite, telSettle, 1u) == 0);
    CHECK(!telSettle.sumCurrentClobberWitnessed);
    CHECK(telSettle.vinBulkMv == 4970u && telSettle.v18Mv == 1800u && telSettle.v10Mv == 1005u);
    CHECK(telSettle.swaMv == 1305u && telSettle.swbMv == 1290u && telSettle.swcMv == 1800u);
    CHECK(approxEq(telSettle.swaCurrentA, 2.0) && approxEq(telSettle.swbCurrentA, 1.5) && approxEq(telSettle.swcCurrentA, 0.5));
    CHECK(telSettle.tempLabel == "105C" && smb.getReg(0x90u, 0x1Bu) == 0x16u);

    // Bus error short-circuits before sleeping/reading R31 and propagates out.error.
    smb.forceErr = -EIO;
    PmicTelemetry telErr;
    CHECK(readPmicTelemetry(smb, 0x90u, S06ExecutionPolicy::SafeHardwareWrite, telErr, 1u) == -EIO);
    CHECK(telErr.error == -EIO);
    smb.forceErr = 0;

    // Replay telemetry: witnesses H06 (R1A=0xAA copied to R1B, bit 1 set, bit 6 cleared -> 0xAA)!
    smb.setReg(0x90u, 0x1Bu, 0x54u);
    PmicTelemetry telRep;
    CHECK(readPmicTelemetry(smb, 0x90u, S06ExecutionPolicy::FaithfulElfReplay, telRep) == 0);
    CHECK(telRep.sumCurrentClobberWitnessed);
    CHECK(smb.getReg(0x90u, 0x1Bu) == 0xAAu); // H06 clobber witnessed!

    // D10-BUG-2 regression: explicit setPmicSumCurrent polarity (0=sum/enable, 1=individual/disable)
    smb.setReg(0x90u, 0x1Au, 0xAAu);
    smb.setReg(0x90u, 0x1Bu, 0x56u);
    CHECK(setPmicSumCurrent(smb, 0x90u, true, S06ExecutionPolicy::SafeHardwareWrite) == 0);
    CHECK(smb.getReg(0x90u, 0x1Bu) == 0x54u); // bit 1 cleared (sum enabled)
    CHECK(setPmicSumCurrent(smb, 0x90u, false, S06ExecutionPolicy::SafeHardwareWrite) == 0);
    CHECK(smb.getReg(0x90u, 0x1Bu) == 0x56u); // bit 1 set (individual rail)
    CHECK(setPmicSumCurrent(smb, 0x90u, true, S06ExecutionPolicy::FaithfulElfReplay) == 0);
    CHECK(smb.getReg(0x90u, 0x1Bu) == 0xA8u); // R1A(0xAA) & ~0x02 = 0xA8
    CHECK(setPmicSumCurrent(smb, 0x90u, false, S06ExecutionPolicy::FaithfulElfReplay) == 0);
    CHECK(smb.getReg(0x90u, 0x1Bu) == 0xAAu); // R1A(0xAA) | 0x02 = 0xAA

    // Voltage write preserves bit 0 and rejects out-of-range in Safe mode
    PmicSettings badCfg = set;
    badCfg.swaMv = 750u;
    CHECK(writePmicSettings(smb, 0x90u, badCfg, S06ExecutionPolicy::SafeHardwareWrite) == -ERANGE);
    set.swaMv = 1400u;
    CHECK(writePmicSettings(smb, 0x90u, set, S06ExecutionPolicy::SafeHardwareWrite) == 0);
    CHECK((smb.getReg(0x90u, 0x21u) & 0x01u) == 0x01u); // bit 0 preserved!
    PmicSettings rbSet;
    CHECK(readPmicSettings(smb, 0x90u, rbSet) == 0 && rbSet.swaMv == 1400u);

    // Anpec switch resolution clears bit 4 in Safe mode
    smb.setReg(0x90u, 0x2Bu, 0x7Au); // bits 5,4,3 set
    CHECK(switchPmicAnpecResolution(smb, 0x90u, false, S06ExecutionPolicy::FaithfulElfReplay) == 0);
    CHECK((smb.getReg(0x90u, 0x2Bu) & 0x10u) == 0x10u); // bit 4 left behind in replay
    CHECK(switchPmicAnpecResolution(smb, 0x90u, false, S06ExecutionPolicy::SafeHardwareWrite) == 0);
    CHECK((smb.getReg(0x90u, 0x2Bu) & 0x38u) == 0x00u); // bits 5,4,3 all cleared in Safe!

    // H09: 10-register maxout_all_limits confirmation gate
    const std::size_t opsBefore = smb.ops.size();
    CHECK(executePmicMaxoutAllLimits(smb, 0x90u, false, S06ExecutionPolicy::SafeHardwareWrite) == -EPERM);
    CHECK(smb.ops.size() == opsBefore); // 0 SMBus writes!
    smb.setReg(0x90u, 0x1Au, 0xFFu);
    smb.setReg(0x90u, 0x1Bu, 0xFFu);
    smb.setReg(0x90u, 0x22u, 0xFFu);
    smb.setReg(0x90u, 0x26u, 0xFFu);
    smb.setReg(0x90u, 0x28u, 0xFFu);
    smb.setReg(0x90u, 0x2Eu, 0xFFu);
    CHECK(executePmicMaxoutAllLimits(smb, 0x90u, true, S06ExecutionPolicy::SafeHardwareWrite) == 0);
    CHECK(smb.getReg(0x90u, 0x1Au) == ((0xFFu & 0xCEu) | 0x21u));
    CHECK(smb.getReg(0x90u, 0x1Bu) == ((0xFFu & 0xF8u) | 0x06u));
    CHECK((smb.getReg(0x90u, 0x1Cu) & 0xFCu) == 0xFCu);
    CHECK((smb.getReg(0x90u, 0x1Eu) & 0xFCu) == 0xFCu);
    CHECK((smb.getReg(0x90u, 0x1Fu) & 0xFCu) == 0xFCu);
    CHECK((smb.getReg(0x90u, 0x20u) & 0xCFu) == 0xCFu);
    CHECK(smb.getReg(0x90u, 0x22u) == ((0xFFu & 0x03u) | 0xA4u));
    CHECK(smb.getReg(0x90u, 0x26u) == ((0xFFu & 0x03u) | 0xA4u));
    CHECK(smb.getReg(0x90u, 0x28u) == ((0xFFu & 0xCFu) | 0x20u));
    CHECK(smb.getReg(0x90u, 0x2Eu) == ((0xFFu & 0xF8u) | 0x04u));

    // ren_hack (+650 mV readback, write mapping) & Synch All SWA/SWB across multiple DIMMs
    CHECK(applyRenesasHackReadMv(1100u, true) == 1750u);
    unsigned hwMv = 0u;
    CHECK(encodeRenesasHackWriteMv(2090u, true, S06ExecutionPolicy::SafeHardwareWrite, hwMv) == 0 && hwMv == 1435u);
    CHECK(encodeRenesasHackWriteMv(1750u, true, S06ExecutionPolicy::SafeHardwareWrite, hwMv) == 0 && hwMv == 1100u);
    CHECK(encodeRenesasHackWriteMv(1445u, true, S06ExecutionPolicy::SafeHardwareWrite, hwMv) == -ERANGE);
    {
        MockSmbus syncSmb;
        syncSmb.setReg(0x90u, 0x2Fu, 0x04u);
        syncSmb.setReg(0x92u, 0x2Fu, 0x04u);
        syncSmb.setReg(0x90u, 0x2Bu, 0x42u); // 5 mV step
        syncSmb.setReg(0x92u, 0x2Bu, 0x42u);
        syncSmb.setReg(0x90u, 0x27u, 0x78u); // SWC = 1800 mV
        syncSmb.setReg(0x92u, 0x27u, 0x78u);
        CHECK(syncAllPmicRailVoltage(syncSmb, {0x90u, 0x92u}, false, 1850u, true,
                                     S06ExecutionPolicy::SafeHardwareWrite) == 0);
        CHECK(syncAllPmicRailVoltage(syncSmb, {0x90u, 0x92u}, true, 1250u, false,
                                     S06ExecutionPolicy::SafeHardwareWrite) == 0);
        PmicSettings s0, s2;
        CHECK(readPmicSettings(syncSmb, 0x90u, s0) == 0 && s0.swaMv == 1200u && s0.swbMv == 1250u);
        CHECK(readPmicSettings(syncSmb, 0x92u, s2) == 0 && s2.swaMv == 1200u && s2.swbMv == 1250u);
    }

    // EC_PMIC2 + H07 (0xCF9 hard-reset gate) + H08 (lower clamp underflow)
    {
        MockEc ec;
        MockLowLevelBus bus;
        EcPmic2ApplyRequest req;
        req.slot = 1u;
        req.swaMv = 700u; // < 800 mV -> H08!
        req.swbMv = 1100u;
        req.swcMv = 1800u;
        CHECK(applyEcPmic2(ec, bus, req, S06ExecutionPolicy::SafeHardwareWrite) == -ERANGE);
        CHECK(ec.writes.empty() && bus.ioWrites.empty());

        req.swaMv = 1100u;
        req.swcMv = 1400u; // < 1500 mV -> H08!
        CHECK(applyEcPmic2(ec, bus, req, S06ExecutionPolicy::SafeHardwareWrite) == -ERANGE);
        CHECK(ec.writes.empty());

        // Safe-Mode NaN/Inf OCP & slot >= 8 rejection (0 EC writes) + EC[1,0x78] RMW bits [1:0] preservation
        req.swcMv = 1800u;
        req.ocpA = std::numeric_limits<double>::quiet_NaN();
        CHECK(applyEcPmic2(ec, bus, req, S06ExecutionPolicy::SafeHardwareWrite) == -ERANGE);
        CHECK(ec.writes.empty());
        req.ocpA = std::numeric_limits<double>::infinity();
        CHECK(applyEcPmic2(ec, bus, req, S06ExecutionPolicy::SafeHardwareWrite) == -ERANGE);
        CHECK(ec.writes.empty());
        req.ocpA = 4.0;
        req.slot = 8u; // out of [0..7]
        CHECK(applyEcPmic2(ec, bus, req, S06ExecutionPolicy::SafeHardwareWrite) == -ERANGE);
        CHECK(ec.writes.empty());

        // Verify EC[1, 0x78] RMW preserves bits [1:0] and Replay NaN never programs MAX 7.875A (code 63)
        req.slot = 1u;
        ec.ram[0x0178u] = 0x03u;
        CHECK(applyEcPmic2(ec, bus, req, S06ExecutionPolicy::SafeHardwareWrite) == 0);
        CHECK(ec.ram[0x0178u] == static_cast<std::uint8_t>((32u << 2u) | 0x03u)); // 4.0A=code 32, bits[1:0]=3 preserved!
        req.ocpA = std::numeric_limits<double>::quiet_NaN();
        ec.ram[0x0178u] = 0x02u;
        CHECK(applyEcPmic2(ec, bus, req, S06ExecutionPolicy::FaithfulElfReplay) == 0);
        CHECK(ec.ram[0x0178u] == static_cast<std::uint8_t>((1u << 2u) | 0x02u)); // NaN->min code 1 (never 63), bits[1:0]=2!
        req.ocpA = 4.0;
        ec.writes.clear();

        // FaithfulElfReplay witnesses H08 wrap-around!
        req.swaMv = 700u;
        req.swcMv = 1800u;
        EcPmic2ApplyReport repWrap;
        CHECK(applyEcPmic2(ec, bus, req, S06ExecutionPolicy::FaithfulElfReplay, &repWrap) == 0);
        CHECK(repWrap.lowerUnderflowWrappedWitnessed);
        CHECK(ec.ram[0x0175u] == 0xD8u); // (-20 & 0x7F) << 1 = 0xD8 = 1340 mV lethal wrap!

        // H07: requestHardResetCf9 blocked in SafeHardwareWrite without BOTH allowHardReset & hardResetConfirmed!
        ec.writes.clear();
        bus.ioWrites.clear();
        EcPmic2ApplyRequest resetReq;
        resetReq.swaMv = 1100u;
        resetReq.swbMv = 1100u;
        resetReq.swcMv = 1800u;
        resetReq.requestHardResetCf9 = true;
        resetReq.allowHardReset = false;
        resetReq.hardResetConfirmed = false;
        CHECK(applyEcPmic2(ec, bus, resetReq, S06ExecutionPolicy::SafeHardwareWrite) == -EPERM);
        CHECK(ec.writes.empty() && bus.ioWrites.empty());

        resetReq.hardResetConfirmed = true; // still missing allowHardReset!
        CHECK(applyEcPmic2(ec, bus, resetReq, S06ExecutionPolicy::SafeHardwareWrite) == -EPERM);
        CHECK(bus.ioWrites.empty());

        // Replay mode records intent only -- NEVER writes live 0xCF9 I/O!
        EcPmic2ApplyReport repReplayReset;
        CHECK(applyEcPmic2(ec, bus, resetReq, S06ExecutionPolicy::FaithfulElfReplay, &repReplayReset) == 0);
        CHECK(repReplayReset.hardResetIntentRecordedOnly && !repReplayReset.hardResetExecuted);
        CHECK(bus.ioWrites.empty());

        // Explicit mock opt-in + confirmation executes exact outb(0xCF9, 0x0E)
        resetReq.allowHardReset = true;
        resetReq.hardResetConfirmed = true;
        resetReq.triggerPwrgd = true;
        resetReq.renHack = true;
        EcPmic2ApplyReport repMockReset;
        CHECK(applyEcPmic2(ec, bus, resetReq, S06ExecutionPolicy::SafeHardwareWrite, &repMockReset) == 0);
        CHECK(repMockReset.hardResetExecuted && bus.ioWrites.size() == 1u);
        CHECK(bus.ioWrites[0].port == 0x0CF9u && bus.ioWrites[0].width == 1 && bus.ioWrites[0].value == 0x0Eu);

        // BUG-C1/C2/C3 regression: applyEcPmic2 RMW preservation masks & EC_PMIC2 threshold ladders:
        //   0x73 keep [7:6] (0xC0); 0x74 keep bit 0 (0x01) with highVMode driving 0x38 (bits 5,4,3);
        //   0x75..0x77 keep bit 0 (0x01); 0x78 keep [1:0] (0x03); 0x7A keep [7:2] (0xFC).
        {
            MockEc rmwEc;
            MockLowLevelBus rmwBus;
            rmwEc.ram[0x0173u] = 0xC0u;
            rmwEc.ram[0x0174u] = 0x11u; // bit 4=1 must be CLEARED when highVMode=false; bit 0=1 preserved!
            rmwEc.ram[0x0175u] = 0x01u;
            rmwEc.ram[0x0176u] = 0x01u;
            rmwEc.ram[0x0177u] = 0x01u;
            rmwEc.ram[0x0178u] = 0x03u;
            rmwEc.ram[0x017Au] = 0xFCu; // bits [7:2] must be preserved!
            EcPmic2ApplyRequest rmwReq;
            rmwReq.slot = 2u;
            // Off-grid EC_PMIC2 thresholds: FSW 751->1, 1001->2, 1251->3; V18 1750->1; V10 950->1
            rmwReq.fswAKhz = 751u;
            rmwReq.fswBKhz = 1001u;
            rmwReq.fswCKhz = 1251u;
            rmwReq.v18Mv = 1750u;
            rmwReq.v10Mv = 950u;
            rmwReq.highVMode = false;
            rmwReq.renHack = true;
            rmwReq.renHackVdroop = false;
            rmwReq.swaMv = 1100u;
            rmwReq.swbMv = 1150u;
            rmwReq.swcMv = 1800u;
            rmwReq.ocpA = 4.0;
            CHECK(applyEcPmic2(rmwEc, rmwBus, rmwReq, S06ExecutionPolicy::SafeHardwareWrite) == 0);
            CHECK(rmwEc.ram[0x0173u] == static_cast<std::uint8_t>(0xC0u | 1u | (2u << 2u) | (3u << 4u)));
            CHECK(rmwEc.ram[0x0174u] == static_cast<std::uint8_t>((1u << 6u) | 0x00u | (1u << 1u) | 0x01u));
            CHECK((rmwEc.ram[0x0174u] & 0x38u) == 0x00u); // bits 5,4,3 all cleared!
            CHECK((rmwEc.ram[0x0175u] & 0x01u) == 0x01u);
            CHECK((rmwEc.ram[0x0176u] & 0x01u) == 0x01u);
            CHECK((rmwEc.ram[0x0177u] & 0x01u) == 0x01u);
            CHECK((rmwEc.ram[0x0178u] & 0x03u) == 0x03u);
            CHECK(rmwEc.ram[0x017Au] == 0xFDu); // upper 0xFC preserved, bit 0 set!

            // highVMode=true must set ALL of bits 5,4,3 (0x38) and check remaining threshold ladder edges
            rmwEc.ram[0x0174u] = 0x01u;
            rmwEc.ram[0x017Au] = 0xA8u;
            rmwReq.highVMode = true;
            rmwReq.renHack = false;
            rmwReq.renHackVdroop = true;
            rmwReq.fswAKhz = 750u;  // <=750 -> 0
            rmwReq.fswBKhz = 1000u; // <=1000 -> 1
            rmwReq.fswCKhz = 1250u; // <=1250 -> 2
            rmwReq.v18Mv = 1901u;   // >1900 -> 3
            rmwReq.v10Mv = 1101u;   // >1100 -> 3
            CHECK(applyEcPmic2(rmwEc, rmwBus, rmwReq, S06ExecutionPolicy::SafeHardwareWrite) == 0);
            CHECK(rmwEc.ram[0x0173u] == static_cast<std::uint8_t>(0xC0u | 0u | (1u << 2u) | (2u << 4u)));
            CHECK(rmwEc.ram[0x0174u] == static_cast<std::uint8_t>((3u << 6u) | 0x38u | (3u << 1u) | 0x01u));
            CHECK(rmwEc.ram[0x017Au] == 0xAAu); // 0xA8 preserved + bit 1 set!
        }

        // detectEcPmic2RenHack & clearEcPmic2VbootDone
        bool renDetected = false;
        CHECK(detectEcPmic2RenHack(ec, 4u, renDetected) == 0 && renDetected);
        ec.ram[0x0170u] = 0x81u;
        CHECK(clearEcPmic2VbootDone(ec) == 0 && ec.ram[0x0170u] == 0x01u);
    }

    // H11: pmic_amd dual-window isolation (temperature_main alias & closeEvent stop_tele)
    {
        MockSmbus dualSmb;
        dualSmb.setReg(0x90u, 0x33u, 0x20u); // Window 0 = 85C
        dualSmb.setReg(0x94u, 0x33u, 0x80u); // Window 1 = 115C
        dualSmb.setReg(0x94u, 0x2Fu, 0x04u);
        dualSmb.setReg(0x94u, 0x21u, 0x78u); // 1100 mV

        AmdPmicDualBankController safeCtrl(S06ExecutionPolicy::SafeHardwareWrite);
        safeCtrl.configureWindow(0u, {0x90u}, false);
        safeCtrl.configureWindow(1u, {0x94u}, true);
        safeCtrl.setTelemetryEnabled(0u, true);
        safeCtrl.setTelemetryEnabled(1u, true);
        CHECK(safeCtrl.runTelemetryWorkerPass(0u, dualSmb) == 0);
        CHECK(safeCtrl.runTelemetryWorkerPass(1u, dualSmb) == 0);
        CHECK(safeCtrl.runSettingsWorkerPass(1u, 0u, dualSmb) == 0);
        CHECK(safeCtrl.windowSelectedSettings(1u).swaMv == 1750u); // +650 mV ren_hack!
        bool alias = true;
        const auto w1Temps = safeCtrl.displayedTemperatures(1u, &alias);
        CHECK(!alias && w1Temps.size() == 1u && w1Temps[0] == "115C");
        safeCtrl.closeWindow(0u);
        CHECK(!safeCtrl.isTelemetryEnabled(0u) && safeCtrl.isTelemetryEnabled(1u)); // Isolated!

        AmdPmicDualBankController repCtrl(S06ExecutionPolicy::FaithfulElfReplay);
        repCtrl.configureWindow(0u, {0x90u}, false);
        repCtrl.configureWindow(1u, {0x94u}, false);
        repCtrl.setTelemetryEnabled(0u, true);
        repCtrl.setTelemetryEnabled(1u, true);
        CHECK(repCtrl.runTelemetryWorkerPass(0u, dualSmb) == 0);
        CHECK(repCtrl.runTelemetryWorkerPass(1u, dualSmb) == 0);
        const auto repTemps = repCtrl.displayedTemperatures(1u, &alias);
        CHECK(alias && repTemps.size() == 1u && repTemps[0] == "85C"); // H11 alias witnessed!
        repCtrl.closeWindow(0u);
        CHECK(!repCtrl.isTelemetryEnabled(1u)); // H11 cross-window stop witnessed!
    }

    // H12: pmic_raw double-call quirk
    {
        PmicRawController repRaw(S06ExecutionPolicy::FaithfulElfReplay);
        CHECK(repRaw.maxSupportedDimms() == 4u);
        CHECK(repRaw.refreshRegisters(smb, 0x90u, 16u) == 0 && repRaw.cachedRegisters().size() == 16u);
        CHECK(repRaw.refreshRegisters(smb, 0x90u, 16u) == 0 && repRaw.cachedRegisters().empty() && repRaw.earlyReturnClearWitnessed());

        PmicRawController safeRaw(S06ExecutionPolicy::SafeHardwareWrite);
        CHECK(safeRaw.maxSupportedDimms() == 8u);
        CHECK(safeRaw.refreshRegisters(smb, 0x90u, 16u) == 0 && safeRaw.cachedRegisters().size() == 16u);
        CHECK(safeRaw.refreshRegisters(smb, 0x90u, 16u) == 0 && safeRaw.cachedRegisters().size() == 16u && !safeRaw.earlyReturnClearWitnessed());
    }
}

// ============================================================================
// Group 4: DDR5 CKD (25B) & RCD (JESD82-511 576B, RW04 Guard, DFE, H14)
// ============================================================================
void testGroup4CkdAndRcd() {
    // DDR5 CKD discovery + exact 25-byte map
    MockSmbus ckdBus;
    ckdBus.presentAddrs.insert(0xB0u);
    ckdBus.presentAddrs.insert(0xB4u);
    const auto foundCkd = discoverDdr5CkdAddresses(ckdBus, {0xA0u, 0xA2u, 0xA4u});
    CHECK(foundCkd.size() == 2u && foundCkd[0] == 0xB0u && foundCkd[1] == 0xB4u);

    std::array<std::uint8_t, 25> ckdIn;
    for (std::size_t i = 0; i < 25u; ++i) ckdIn[i] = static_cast<std::uint8_t>(0x10u + i);
    ckdBus.ops.clear();
    CHECK(writeDdr5CkdRegs(ckdBus, 0xB0u, ckdIn) == 0);
    CHECK(ckdBus.ops.size() == 25u);
    for (std::size_t i = 0; i < 25u; ++i) {
        CHECK(ckdBus.ops[i].write && ckdBus.ops[i].cmd == kDdr5CkdRegOffsets[i]);
    }
    std::array<std::uint8_t, 25> ckdOut;
    CHECK(readDdr5CkdRegs(ckdBus, 0xB0u, ckdOut) == 0 && ckdOut == ckdIn);

    // F19: DDR5_CKD structured bit-packing helper (RW00[7:4] inverted QCK polarity & RW40..42 BCD)
    {
        std::array<std::uint8_t, 25> base;
        base.fill(0u);
        base[1] = 0xA0u; // upper nibble [7:4] must be preserved
        base[3] = 0xCCu; // reserved bits preserved
        base[4] = 0xE0u; // bits [7:5] preserved
        base[8] = 0x7Cu; // RW28[6:2] preserved
        base[9] = 0xFCu; // RW29[7:2] preserved
        base[15] = 0x77u; // RW45 untouched
        Ddr5CkdConfig cfg;
        cfg.rw00HostMode = 2u;
        cfg.rw00PllMode = 1u;
        cfg.qckEnabled[0] = ckdQckEnabledFromComboIndex(0); // Enabled -> bit 4 = 1
        cfg.qckEnabled[1] = ckdQckEnabledFromComboIndex(1); // Disabled -> bit 5 = 0
        cfg.qckEnabled[2] = ckdQckEnabledFromComboIndex(0); // Enabled -> bit 6 = 1
        cfg.qckEnabled[3] = ckdQckEnabledFromComboIndex(1); // Disabled -> bit 7 = 0
        cfg.rw01OutputBits = {{true, false, true, true}};
        cfg.rw02Fields = {{1u, 2u, 3u, 1u}};
        cfg.rw03LoField = 3u;
        cfg.rw03HiField = 2u;
        cfg.rw04To07Fields = {{5u, 10u, 15u, 31u}};
        cfg.rw28Bit0 = true;
        cfg.rw28Bit1 = false;
        cfg.rw28Bit7 = true;
        cfg.rw29Bit0 = false;
        cfg.rw29Bit1 = true;
        cfg.rw40Bcd = 47u;
        cfg.rw41To42Bcd = 2026u;
        cfg.rw4eRaw = 0x99u;

        std::array<std::uint8_t, 25> packed;
        CHECK(packDdr5CkdConfig(cfg, base, packed) == 0);
        CHECK(packed[0] == static_cast<std::uint8_t>(0x02u | (1u << 2u) | (1u << 4u) | (1u << 6u)));
        CHECK(packed[1] == 0xADu); // 0xA0 | 0x0D
        CHECK(packed[2] == static_cast<std::uint8_t>(1u | (2u << 2u) | (3u << 4u) | (1u << 6u)));
        CHECK(packed[3] == 0xEFu); // 0xCC | 0x03 | 0x20
        CHECK(packed[4] == 0xE5u);
        CHECK(packed[8] == 0xFDu); // 0x7C | 0x01 | 0x80
        CHECK(packed[9] == 0xFEu); // 0xFC | 0x02
        CHECK(packed[10] == 0x47u);
        CHECK(packed[11] == 0x20u && packed[12] == 0x26u);
        CHECK(packed[15] == 0x77u && packed[24] == 0x99u);

        Ddr5CkdConfig unpacked;
        CHECK(unpackDdr5CkdConfig(packed, unpacked) == 0);
        CHECK(unpacked.rw00HostMode == 2u && unpacked.rw00PllMode == 1u);
        CHECK(ckdQckComboIndexFromEnabled(unpacked.qckEnabled[0]) == 0);
        CHECK(ckdQckComboIndexFromEnabled(unpacked.qckEnabled[1]) == 1);
        CHECK(unpacked.rw40Bcd == 47u && unpacked.rw41To42Bcd == 2026u && unpacked.rw4eRaw == 0x99u);

        cfg.rw40Bcd = 100u;
        CHECK(packDdr5CkdConfig(cfg, base, packed) == -ERANGE);
        packed[10] = 0xABu;
        CHECK(unpackDdr5CkdConfig(packed, unpacked) == -EINVAL);
    }

    // DDR5 RCD JESD82-511 framing, P0 zero-write discovery, H14, 576B snapshot, RW04 guard, DFE errors
    MockRcdSmbus rcdBus;
    rcdBus.presentRcds.insert(0xB0u);
    rcdBus.presentRcds.insert(0xB2u);
    rcdBus.ops.clear();
    const auto foundRcd = discoverDdr5RcdAddresses(rcdBus);
    CHECK(foundRcd.size() == 2u && foundRcd[0] == 0xB0u && foundRcd[1] == 0xB2u);
    // P0 VRM safety: SafeHardwareWrite MUST emit ZERO SMBus writes during discovery!
    CHECK(rcdBus.ops.empty());
    // FaithfulElfReplay preserves legacy 0x80=0x00 write probe for offline audit
    const auto foundRcdReplay = discoverDdr5RcdAddresses(rcdBus, S06ExecutionPolicy::FaithfulElfReplay);
    CHECK(foundRcdReplay.size() == 2u && rcdBus.ops.size() == 8u);
    rcdBus.ops.clear();

    // Exact 8W write framing + H14 guard
    const std::uint8_t dwIn[4] = {0x11u, 0x22u, 0x33u, 0x44u};
    rcdBus.ops.clear();
    CHECK(writeRcdDword(rcdBus, 0xB0u, 0u, 0u, 0x10u, dwIn, 4u, S06ExecutionPolicy::SafeHardwareWrite) == 0);
    CHECK(rcdBus.ops.size() == 8u);
    CHECK(rcdBus.ops[0].cmd == 0x8Cu && rcdBus.ops[4].val == 0x44u && rcdBus.ops[7].cmd == 0x4Cu && rcdBus.ops[7].val == 0x11u);

    // Exact 4W + 5R read framing (D10-BUG-1: wire returns MSB-first [0x44, 0x33, 0x22, 0x11] -> out=[0x11, 0x22, 0x33, 0x44])
    rcdBus.ops.clear();
    std::array<std::uint8_t, 4> dwOut;
    CHECK(readRcdDword(rcdBus, 0xB0u, 0u, 0u, 0x10u, dwOut) == 0);
    CHECK(rcdBus.ops.size() == 9u);
    CHECK(rcdBus.ops[0].write && rcdBus.ops[0].cmd == 0x80u);
    CHECK(rcdBus.ops[3].write && rcdBus.ops[3].cmd == 0x40u);
    CHECK(!rcdBus.ops[4].write && rcdBus.ops[4].cmd == 0x80u);
    CHECK(!rcdBus.ops[5].write && rcdBus.ops[5].val == 0x44u);
    CHECK(!rcdBus.ops[6].write && rcdBus.ops[6].val == 0x33u);
    CHECK(!rcdBus.ops[7].write && rcdBus.ops[7].val == 0x22u);
    CHECK(!rcdBus.ops[8].write && rcdBus.ops[8].cmd == 0x40u && rcdBus.ops[8].val == 0x11u);
    CHECK(dwOut[0] == 0x11u && dwOut[1] == 0x22u && dwOut[2] == 0x33u && dwOut[3] == 0x44u);

    // H14: empty/short payload rejected in SafeHardwareWrite; witnesses missing Stop 0x4C in Replay
    const std::size_t opsBeforeH14 = rcdBus.ops.size();
    CHECK(writeRcdDword(rcdBus, 0xB0u, 0u, 0u, 0x10u, nullptr, 0u, S06ExecutionPolicy::SafeHardwareWrite) == -EINVAL);
    CHECK(writeRcdDword(rcdBus, 0xB0u, 0u, 0u, 0x10u, dwIn, 3u, S06ExecutionPolicy::SafeHardwareWrite) == -EINVAL);
    CHECK(rcdBus.ops.size() == opsBeforeH14);
    CHECK(writeRcdDword(rcdBus, 0xB0u, 0u, 0u, 0x10u, nullptr, 0u, S06ExecutionPolicy::FaithfulElfReplay) == 0);
    CHECK(rcdBus.h14MissingStopSeen);

    // 14-vector 576B snapshot + RW04 = 0x00 bulk-write safety guard
    Ddr5RcdSnapshot snapIn;
    for (std::size_t i = 0; i < 96u; ++i) {
        snapIn.chCommon[0][i] = static_cast<std::uint8_t>((i * 3u + 1u) & 0xFFu);
        snapIn.chCommon[1][i] = static_cast<std::uint8_t>((i * 5u + 2u) & 0xFFu);
    }
    snapIn.chCommon[0][4] = 0xFFu; // Attempt to set RW04 Command Space!
    snapIn.chCommon[1][4] = 0xAAu;
    for (std::size_t pg = 0; pg < 6u; ++pg) {
        for (std::size_t i = 0; i < 32u; ++i) {
            snapIn.chPaged[0][pg][i] = static_cast<std::uint8_t>(0x80u + pg * 8u + (i & 7u));
            snapIn.chPaged[1][pg][i] = static_cast<std::uint8_t>(0xC0u + pg * 8u + (i & 7u));
        }
    }
    rcdBus.rw04NonZeroSeen = false;
    rcdBus.ops.clear();
    CHECK(writeRcdFullSnapshot(rcdBus, 0xB0u, snapIn, S06ExecutionPolicy::SafeHardwareWrite) == 0);
    CHECK(!rcdBus.rw04NonZeroSeen && rcdBus.lastRw04Written == 0x00u); // RW04 guard enforced!

    // D10-R10-05: verify writeRcdFullSnapshot paged order is ChA PG0..5 BEFORE ChB PG0..5!
    {
        // Common space = 2 channels * 24 dwords * 8 ops = 384 ops.
        // Paged space starts at op 384: first 6*8=48 dwords MUST be ch=0 (PG0..5), next 48 ch=1 (PG0..5).
        CHECK(rcdBus.ops.size() == (48u + 96u) * 8u);
        for (std::size_t d = 0u; d < 48u; ++d) {
            const std::size_t baseOp = 384u + d * 8u;
            CHECK(rcdBus.ops[baseOp + 1u].val == 0u); // ChA
            CHECK(rcdBus.ops[baseOp + 2u].val == static_cast<std::uint8_t>(d / 8u)); // PG0..5
        }
        for (std::size_t d = 0u; d < 48u; ++d) {
            const std::size_t baseOp = 384u + (48u + d) * 8u;
            CHECK(rcdBus.ops[baseOp + 1u].val == 1u); // ChB
            CHECK(rcdBus.ops[baseOp + 2u].val == static_cast<std::uint8_t>(d / 8u)); // PG0..5
        }
    }

    Ddr5RcdSnapshot snapOut;
    rcdBus.ops.clear();
    CHECK(readRcdFullSnapshot(rcdBus, 0xB0u, snapOut) == 0);
    CHECK(snapOut.chCommon[0][4] == 0x00u && snapOut.chCommon[1][4] == 0x00u);
    snapIn.chCommon[0][4] = 0x00u;
    snapIn.chCommon[1][4] = 0x00u;
    // D10-R10-05: 12 shared common regs mirror ChA -> ChB; non-shared regs remain independent!
    static const std::uint8_t kShared[12] = {
        0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u,
        0x06u, 0x07u, 0x10u, 0x27u, 0x2Au, 0x30u
    };
    auto expectedChBCommon = snapIn.chCommon[1];
    for (std::size_t i = 0u; i < 12u; ++i) {
        expectedChBCommon[kShared[i]] = snapIn.chCommon[0][kShared[i]];
    }
    CHECK(snapOut.chCommon[0] == snapIn.chCommon[0] && snapOut.chCommon[1] == expectedChBCommon);
    CHECK(snapOut.chCommon[1][0x08u] == snapIn.chCommon[1][0x08u] &&
          snapOut.chCommon[1][0x08u] != snapOut.chCommon[0][0x08u]);
    CHECK(snapOut.chPaged[0][5] == snapIn.chPaged[0][5] && snapOut.chPaged[1][5] == snapIn.chPaged[1][5]);
    // Verify readRcdFullSnapshot paged order: 48 common dwords (48*9=432 ops), then ChA PG0..5, then ChB PG0..5
    CHECK(rcdBus.ops.size() == (48u + 96u) * 9u);
    CHECK(rcdBus.ops[432u + 1u].val == 0u && rcdBus.ops[432u + 2u].val == 0u); // ChA PG0
    CHECK(rcdBus.ops[432u + 8u * 9u + 1u].val == 0u && rcdBus.ops[432u + 8u * 9u + 2u].val == 1u); // ChA PG1 (not ChB PG0!)
    CHECK(rcdBus.ops[432u + 48u * 9u + 1u].val == 1u && rcdBus.ops[432u + 48u * 9u + 2u].val == 0u); // ChB PG0

    // executeRcdCommand is the sole path writing non-zero RW04, and RMW preserves RW05..RW07 without byte-swap
    const std::uint8_t rw05Before = rcdBus.mem[MockRcdSmbus::key(0u, 0u, 0x05u)];
    const std::uint8_t rw06Before = rcdBus.mem[MockRcdSmbus::key(0u, 0u, 0x06u)];
    const std::uint8_t rw07Before = rcdBus.mem[MockRcdSmbus::key(0u, 0u, 0x07u)];
    CHECK(executeRcdCommand(rcdBus, 0xB0u, 0x55u) == 0);
    CHECK(rcdBus.rw04NonZeroSeen && rcdBus.lastRw04Written == 0x55u);
    CHECK(rcdBus.mem[MockRcdSmbus::key(0u, 0u, 0x05u)] == rw05Before);
    CHECK(rcdBus.mem[MockRcdSmbus::key(0u, 0u, 0x06u)] == rw06Before);
    CHECK(rcdBus.mem[MockRcdSmbus::key(0u, 0u, 0x07u)] == rw07Before);

    // DFE Error Counter FIFO (PG0 RW31 |= 0x04 + 8xLE16 from PG2 RW60 per channel)
    rcdBus.dfeFifoActive = true;
    for (std::size_t i = 0; i < 8u; ++i) {
        rcdBus.dfeErrors[0][i] = static_cast<std::uint16_t>(100u + i);
        rcdBus.dfeErrors[1][i] = static_cast<std::uint16_t>(2000u + i * 7u);
    }
    std::array<std::uint16_t, 8> chA, chB;
    CHECK(readRcdDfeErrors(rcdBus, 0xB0u, chA, chB) == 0);
    CHECK((rcdBus.mem[MockRcdSmbus::key(0u, 0u, 0x31u)] & 0x04u) == 0x04u);
    CHECK((rcdBus.mem[MockRcdSmbus::key(1u, 0u, 0x31u)] & 0x04u) == 0x04u);
    CHECK(chA == rcdBus.dfeErrors[0] && chB == rcdBus.dfeErrors[1]);
    rcdBus.dfeFifoActive = false;

    // Bitfield helpers & RcdPanelCoordinator (all 4 workers + bounded shutdown + rcd_dump.txt)
    const std::uint8_t bf = rcdSetBitfield(0xA5u, 2u, 4u, 0x05u);
    CHECK(rcdGetBitfield(bf, 2u, 4u) == 0x05u);
    RcdPanelCoordinator coord;
    Ddr5RcdSnapshot workerSnap;
    CHECK(coord.runWorkingThreadRead(rcdBus, 0xB0u, workerSnap) == 0);
    CHECK(coord.runWritingThreadWrite(rcdBus, 0xB0u, workerSnap, S06ExecutionPolicy::SafeHardwareWrite) == 0);
    rcdBus.dfeFifoActive = true;
    CHECK(coord.runErrorThreadPoll(rcdBus, 0xB0u) == 0 && coord.lastChAErrors() == rcdBus.dfeErrors[0]);
    rcdBus.dfeFifoActive = false;
    std::string dumpText;
    CHECK(coord.runDumperThread(rcdBus, {0xB0u}, dumpText) == 0);
    CHECK(dumpText.find("RCD 0xB0") != std::string::npos && dumpText.find("PG5 RW60..RW7F") != std::string::npos);
    // D10-R10-05: CHA PG5 must appear BEFORE CHB PG0 in formatRcdDumpText!
    const std::size_t posChaPg5 = dumpText.find("CHA PG5 RW60..RW7F");
    const std::size_t posChbPg0 = dumpText.find("CHB PG0 RW60..RW7F");
    CHECK(posChaPg5 != std::string::npos && posChbPg0 != std::string::npos && posChaPg5 < posChbPg0);
    coord.setErrorWindowOpen(true);
    coord.setWorkerRunning(0u, true);
    MockClock rcdClk;
    const auto stuckRep = coord.closeAllBounded(rcdClk, 5u, 1000u);
    CHECK(stuckRep.timedOut && stuckRep.error == -ETIMEDOUT && stuckRep.polls == 5u);
    coord.setWorkerRunning(0u, false);
    const auto okRep = coord.closeAllBounded(rcdClk, 5u, 1000u);
    CHECK(okRep.error == 0 && okRep.errorWindowClosed && !coord.isErrorWindowOpen());
}

// ============================================================================
// Group 5: DIMM Flex 1/2/3 & Bounded Worker Shutdown (H15)
// ============================================================================
void testGroup5DimmFlex() {
    CHECK(dimmFlexTempEcReg(DimmFlexGen::AdlFlex1, "ROG MAXIMUS") == 0x02u);
    CHECK(dimmFlexTempEcReg(DimmFlexGen::ArlFlex2, "ROG STRIX Z890-E") == 0x05u);
    CHECK(dimmFlexTempEcReg(DimmFlexGen::ArlFlex2, "ROG MAXIMUS Z890") == 0x02u);
    CHECK(dimmFlexTempEcReg(DimmFlexGen::NvlFlex3, "ROG STRIX NVL") == 0x0Du);

    MockEc ec;
    ec.ram[0x01C1u] = 1u;
    ec.ram[0x01C5u] = 2u; // displayed activeLevel == 3
    ec.ram[0x01C6u] = 45u;
    ec.ram[0x01C7u] = 55u;
    ec.ram[0x010Du] = 48u;
    DimmFlexStatus st;
    CHECK(readDimmFlexStatus(ec, DimmFlexGen::NvlFlex3, "ANY", st) == 0);
    CHECK(st.enabled && st.activeLevel == 3u && st.temperatureC == 48u);
    CHECK(st.thresholdL1C == 45u && st.thresholdL2C == 55u);

    CHECK(setDimmFlexEnable(ec, false) == 0 && ec.ram[0x01C1u] == 0u);
    CHECK(setDimmFlexThresholds(ec, 40u, 60u) == 0 && ec.ram[0x01C6u] == 40u && ec.ram[0x01C7u] == 60u);

    // .sav CSV profile round-trip + D10-R10-04 trailing comma / multi-row support + malformed rejection
    const std::vector<std::uint32_t> prof = {32u, 38u, 38u, 76u};
    const std::string csv = encodeDimmFlexProfileCsv(prof);
    CHECK(csv == "32,38,38,76");
    std::vector<std::uint32_t> parsed;
    CHECK(decodeDimmFlexProfileCsv(csv, parsed) == 0 && parsed == prof);
    CHECK(decodeDimmFlexProfileCsv("32,38,38,76,\n", parsed) == 0 && parsed == prof);
    std::vector<std::vector<std::uint32_t>> rows;
    CHECK(decodeDimmFlexProfileTable("32,38,\n40,42,\r\n\n", rows) == 0);
    CHECK(rows.size() == 2u && rows[0].size() == 2u && rows[0][1] == 38u && rows[1][0] == 40u && rows[1][1] == 42u);
    CHECK(decodeDimmFlexProfileCsv("32,38,\n40,42,\n", parsed) == 0 && parsed.size() == 4u && parsed[3] == 42u);
    CHECK(decodeDimmFlexProfileCsv("", parsed) == -EINVAL);
    CHECK(decodeDimmFlexProfileCsv(",", parsed) == -EINVAL);
    CHECK(decodeDimmFlexProfileCsv("32,,38", parsed) == -EINVAL);
    CHECK(decodeDimmFlexProfileCsv("32,38,,", parsed) == -EINVAL);
    CHECK(decodeDimmFlexProfileCsv("32,abc,38", parsed) == -EINVAL);

    // H15: UI-thread combo snapshot + bounded wait (defeats infinite spin deadlock!)
    MockClock clk;
    DimmFlexWorkerCoordinator safeFlex(DimmFlexGen::NvlFlex3, S06ExecutionPolicy::SafeHardwareWrite);
    safeFlex.snapshotComboIndexOnUiThread(2);
    CHECK(safeFlex.comboIndexSnapshot() == 2);
    safeFlex.setWorkerBusyForTest(true);
    const auto timeoutRep = safeFlex.stopAndWaitBounded(clk, 10u, 1000u);
    CHECK(timeoutRep.error == -ETIMEDOUT && timeoutRep.polls == 10u && clk.nowUs() == 10000u);
    CHECK(safeFlex.isStopRequested());

    DimmFlexWorkerCoordinator repFlex(DimmFlexGen::AdlFlex1, S06ExecutionPolicy::FaithfulElfReplay);
    repFlex.setWorkerBusyForTest(true);
    const auto repStop = repFlex.stopAndWaitBounded(clk, 4u, 1000u);
    CHECK(repStop.error == -ETIMEDOUT && repStop.spinDeadlockHazardWitnessed);
}

// ============================================================================
// Group 6: MemTime (NVL/ARL/GNR) & Hidden DRAM Tuners (R8 #1-#4, #6; H01, H16, H17)
// ============================================================================
void testGroup6MemTimeAndTuners() {
    // resolveIntelMchbar (Intel 0x8086 gate + 32-bit ARL vs 64-bit NVL + invalid 0xFFFFFFFF / zero-base rejection)
    {
        MockLowLevelBus bus;
        bus.pci[0x00u] = 0x7D008086u; // Intel host bridge (vendor 0x8086)
        bus.pci[0x48u] = 0xFEDC0001u;
        bus.pci[0x4Cu] = 0x00000002u;
        std::uint64_t arlBar = 0u, nvlBar = 0u;
        CHECK(resolveIntelMchbar(bus, false, arlBar) == 0 && arlBar == 0xFEDC0000ULL);
        CHECK(resolveIntelMchbar(bus, true, nvlBar) == 0 && nvlBar == 0x00000002FEDC0000ULL);

        std::uint64_t badBar = 0x1234ULL;
        bus.pci[0x48u] = 0xFFFFFFFFu;
        CHECK(resolveIntelMchbar(bus, false, badBar) == -ENODEV && badBar == 0u);
        bus.pci[0x48u] = 0xFEDC0001u;
        bus.pci[0x4Cu] = 0xFFFFFFFFu;
        badBar = 0x1234ULL;
        CHECK(resolveIntelMchbar(bus, true, badBar) == -ENODEV && badBar == 0u);
        bus.pci[0x48u] = 0x00000001u; // enable bit only -> base == 0
        bus.pci[0x4Cu] = 0x00000000u;
        badBar = 0x1234ULL;
        CHECK(resolveIntelMchbar(bus, true, badBar) == -ENODEV && badBar == 0u);

        // P0 AM5 guard: AMD (1022:14d8), 0xFFFFFFFF, or 0x0000 host MUST refuse with -ENODEV
        // BEFORE reading PCI 0x48/0x4C (even when 0x48/0x4C hold AMD values like 0x80 / 0x00800000).
        bus.pci[0x48u] = 0x00000080u;
        bus.pci[0x4Cu] = 0x00800000u;
        for (std::uint32_t nonIntelId : {0x14D81022u, 0x153A1022u, 0xFFFFFFFFu, 0x00000000u}) {
            bus.pci[0x00u] = nonIntelId;
            badBar = 0xDEADULL;
            CHECK(resolveIntelMchbar(bus, true, badBar) == -ENODEV && badBar == 0u);
            badBar = 0xDEADULL;
            CHECK(resolveIntelMchbar(bus, false, badBar) == -ENODEV && badBar == 0u);
        }
    }

    // R8 Delta #1 & #2 + H01: GET_DYNAMIC_FREQ / SET_DYNAMIC_FREQ SAGV switch + restore
    {
        MockLowLevelBus bus;
        const std::uint64_t mchbar = 0x00000002FEDC0000ULL;
        bus.simulateNvlSagv = true;
        bus.sagvMchbar = mchbar;
        bus.sagvCurrentPoint = 3u; // Special wrap case: cur==3 -> switch to 1, then restore 3!
        bus.msrReadPayload = (0x2Au << 8u);

        NvlSagvConfig cfg;
        cfg.mchbar = mchbar;
        cfg.maxDynamicFreqPolls = 200u;
        cfg.maxMsrPolls = 100u;

        std::uint32_t val = 0u;
        bool switched = false;
        // target = (3 << 5) = 0x60 -> reqPt == 3 == curPt -> MUST switch to 1 and restore 3!
        CHECK(readNvlTimingMailbox(bus, cfg, 0x10u, 0x60u, 8, 0xFFu,
                                   S06ExecutionPolicy::SafeHardwareWrite, val, &switched) == 0);
        CHECK(switched && val == 0x2Au);
        CHECK(bus.sagvSwitchHistory.size() == 2u && bus.sagvSwitchHistory[0] == 1u && bus.sagvSwitchHistory[1] == 3u);
        CHECK(bus.sagvCurrentPoint == 3u);
        // Defeats H01: ZERO writes to un-based physical 0x5DA0 / 0x5DA4!
        for (std::size_t i = 0; i < bus.memWrites.size(); ++i) {
            CHECK(bus.memWrites[i].phys >= mchbar);
        }
        // Verify extra Rdmsr(0x150) executed (1 msrWrite + >= 2 msrReads)
        unsigned rdCount = 0u;
        for (std::size_t i = 0; i < bus.msrOps.size(); ++i) {
            if (!bus.msrOps[i].write && bus.msrOps[i].reg == 0x150u) ++rdCount;
        }
        CHECK(rdCount == 2u);

        // cur==1 -> switch to 2 -> restore 1
        bus.sagvCurrentPoint = 1u;
        bus.sagvSwitchHistory.clear();
        CHECK(readNvlTimingMailbox(bus, cfg, 0x10u, 0x20u, 8, 0xFFu,
                                   S06ExecutionPolicy::SafeHardwareWrite, val, &switched) == 0);
        CHECK(switched && bus.sagvSwitchHistory[0] == 2u && bus.sagvSwitchHistory[1] == 1u);

        // H01 FaithfulElfReplay witnesses un-based physical 0x5DA4 write!
        bus.memWrites.clear();
        std::uint8_t pt = 0u;
        CHECK(readDynamicFreqSagv(bus, cfg, S06ExecutionPolicy::FaithfulElfReplay, pt) == 0);
        CHECK(!bus.memWrites.empty() && bus.memWrites[0].phys == 0x5DA4u);

        // Bounded timeout on MMIO 0x5DA4[31] stuck (200 polls)
        bus.sagvForceBusyTimeout = true;
        bus.clk.reset();
        CHECK(readDynamicFreqSagv(bus, cfg, S06ExecutionPolicy::SafeHardwareWrite, pt) == -ETIMEDOUT);
        CHECK(bus.clk.delayCalls() == 200u);

        // Bounded timeout on MSR 0x150[63] stuck (100 polls) STILL restores SAGV point!
        bus.sagvForceBusyTimeout = false;
        bus.sagvCurrentPoint = 2u;
        bus.sagvSwitchHistory.clear();
        bus.msrForceBusyTimeout = true;
        bus.clk.reset();
        CHECK(readNvlTimingMailbox(bus, cfg, 0x10u, 0x40u, 8, 0xFFu,
                                   S06ExecutionPolicy::SafeHardwareWrite, val, &switched) == -ETIMEDOUT);
        CHECK(switched && bus.sagvCurrentPoint == 2u); // Restored even on MSR timeout!
        CHECK(bus.clk.delayCalls() == 100u);
    }

    // R8 Delta #3 (CR idx 5), R8 Delta #4 (tRPPB idx 0x3D skip), H16 (ARL post-write poll), ODT Matrix
    {
        CHECK(formatNvlTimingValue(5u, 0u, true) == "1");
        CHECK(formatNvlTimingValue(5u, 1u, true) == "2");
        CHECK(formatNvlTimingValue(5u, 3u, true) == "2");
        CHECK(formatNvlTimingValue(5u, 0u, false) == "0");
        CHECK(formatNvlTimingValue(0u, 36u, true) == "36");

        CHECK(decodeOdtMatrixEnabled(0x00000100u, true));
        CHECK(!decodeOdtMatrixEnabled(0x01000000u, true));
        CHECK(decodeOdtMatrixEnabled(0x01000000u, false));
        CHECK(!decodeOdtMatrixEnabled(0x00000100u, false));
        CHECK(decodeNvlGeardownEnabled(0x00000001u));

        // R8 Delta #4: NVL skips UI index 0x3D (61 = tRPPB) with 0 MSR writes
        MockLowLevelBus bus;
        bool skipped = false;
        CHECK(writeTimingMailbox(bus, true, 0x3Du, 0x05u, 0x00u, 0, 0xFFu, 22u,
                                 S06ExecutionPolicy::SafeHardwareWrite, skipped) == 0);
        CHECK(skipped && bus.msrOps.empty());

        // ARL at 0x3D writes normally
        CHECK(writeTimingMailbox(bus, false, 0x3Du, 0x05u, 0x00u, 0, 0xFFu, 22u,
                                 S06ExecutionPolicy::SafeHardwareWrite, skipped) == 0);
        CHECK(!skipped && !bus.msrOps.empty());

        // H16: ARL post-write busy poll (Safe catches stuck MSR -> -ETIMEDOUT; Replay omits poll -> 0)
        MockLowLevelBus h16Bus;
        h16Bus.msrForceBusyOnWriteOnly = true;
        CHECK(writeTimingMailbox(h16Bus, false, 0x00u, 0x01u, 0x00u, 0, 0xFFu, 32u,
                                 S06ExecutionPolicy::SafeHardwareWrite, skipped, 5u) == -ETIMEDOUT);
        CHECK(writeTimingMailbox(h16Bus, false, 0x00u, 0x01u, 0x00u, 0, 0xFFu, 32u,
                                 S06ExecutionPolicy::FaithfulElfReplay, skipped, 5u) == 0);

        // D10-R10-02: writeTimingMailbox overflow rejection/saturation, GearDown ceil(v/2), & NVL post-GET extra Rdmsr
        {
            CHECK(encodeGear2Timing(0u) == 0u);
            CHECK(encodeGear2Timing(1u) == 1u);
            CHECK(encodeGear2Timing(2u) == 1u);
            CHECK(encodeGear2Timing(3u) == 2u);
            CHECK(encodeGear2Timing(35u) == 18u);
            CHECK(encodeGear2Timing(36u) == 18u);
            CHECK(encodeGear2Timing(0xFFFFFFFFu) == 0x80000000u);

            MockLowLevelBus ovBus;
            CHECK(writeTimingMailbox(ovBus, false, 0x00u, 0x01u, 0x00u, 0, 0x00u, 10u,
                                     S06ExecutionPolicy::SafeHardwareWrite, skipped) == -EINVAL);
            // Value 64 exceeds 6-bit mask 0x3F: Safe rejects with -ERANGE (0 MSR writes); Replay saturates to 63 (not 0!).
            CHECK(writeTimingMailbox(ovBus, false, 0x00u, 0x01u, 0x00u, 0, 0x3Fu, 64u,
                                     S06ExecutionPolicy::SafeHardwareWrite, skipped) == -ERANGE);
            CHECK(ovBus.msrOps.empty());
            ovBus.msrReadPayload = 0xFFFFFF00ULL;
            CHECK(writeTimingMailbox(ovBus, false, 0x00u, 0x01u, 0x00u, 0, 0x3Fu, 64u,
                                     S06ExecutionPolicy::FaithfulElfReplay, skipped) == 0);
            CHECK((ovBus.msr[0x150u] & 0x3Fu) == 0x3Fu); // Saturated to 63, NOT wrapped to 0!

            // GearDown ceil(35/2) = 18 & NVL post-GET extra Rdmsr(0x150)
            MockLowLevelBus gdBus;
            gdBus.msrReadPayload = 0xABCD0000ULL;
            CHECK(writeTimingMailbox(gdBus, true, 0x00u, 0x02u, 0x00u, 0, 0x3Fu, 35u,
                                     S06ExecutionPolicy::SafeHardwareWrite, skipped, 100u, true) == 0);
            CHECK((gdBus.msr[0x150u] & 0xFFFFFFFFULL) == 0xABCD0012ULL); // 18 == 0x12!
            unsigned rdCount = 0u;
            for (std::size_t i = 0; i < gdBus.msrOps.size(); ++i) {
                if (!gdBus.msrOps[i].write && gdBus.msrOps[i].reg == 0x150u) ++rdCount;
            }
            // NVL GET poll (1) + NVL post-GET extra read (1) + NVL SET poll (1) + NVL post-SET extra read (1) = 4 reads!
            CHECK(rdCount == 4u);
        }

        // D10-R10-03: Split tRDPDEN (0x21) 5+5-bit (reg 6 [31:27] + reg 7 [4:0], hiValShift=5)
        {
            MockLowLevelBus splitBus;
            // Seed untouched bits to verify strict RMW preservation on both reg 6 and reg 7
            splitBus.msrReadPayload = 0x05A5A5A5ULL;
            CHECK(writeSplitTrdpdenMailbox(splitBus, false,
                                           kTrdpdenLoReg, 0x00u, kTrdpdenLoShift, kTrdpdenLoMask,
                                           kTrdpdenHiReg, 0x00u, kTrdpdenHiShift, kTrdpdenHiMask,
                                           kTrdpdenHiValShift, 0x2A5u,
                                           S06ExecutionPolicy::SafeHardwareWrite) == 0);
            // Collect the two 0x1F SET writes to MSR 0x150
            std::vector<std::uint64_t> sets;
            for (std::size_t i = 0; i < splitBus.msrOps.size(); ++i) {
                if (splitBus.msrOps[i].write && ((splitBus.msrOps[i].value >> 32u) & 0xFFu) == 0x1Fu) {
                    sets.push_back(splitBus.msrOps[i].value);
                }
            }
            CHECK(sets.size() == 2u);
            // Low 5 bits of 0x2A5 = 0x05 at reg 6 [31:27]
            CHECK(((sets[0] >> 40u) & 0xFFu) == 0x06u);
            CHECK((sets[0] & 0xFFFFFFFFULL) == ((0x05A5A5A5u & 0x07FFFFFFu) | (0x05u << 27u)));
            // High 5 bits of 0x2A5 = 0x15 at reg 7 [4:0] (note mock payload became sets[0] lo)
            CHECK(((sets[1] >> 40u) & 0xFFu) == 0x07u);
            CHECK((sets[1] & 0x1Fu) == 0x15u);
            // Overflow 1024 (> 10-bit 0x3FF) rejected in Safe mode
            CHECK(writeSplitTrdpdenMailbox(splitBus, false,
                                           kTrdpdenLoReg, 0x00u, kTrdpdenLoShift, kTrdpdenLoMask,
                                           kTrdpdenHiReg, 0x00u, kTrdpdenHiShift, kTrdpdenHiMask,
                                           kTrdpdenHiValShift, 1024u,
                                           S06ExecutionPolicy::SafeHardwareWrite) == -ERANGE);

            splitBus.mem[0xFEDC0000ULL + 0x13D98ULL] = 0x12345678ULL;
            std::uint32_t freqReg = 0u;
            CHECK(readIntelMemoryFreqReg(splitBus, 0xFEDC0000ULL, freqReg) == 0 && freqReg == 0x12345678u);
        }

        // F16: ARL / NVL per-MC/Channel RTL & IOL OCMB write (0x8000101F + 0x8000121F / 0x8000111F)
        {
            MockLowLevelBus rtlBus;
            const std::array<std::uint8_t, 4> rtl{{0x40u, 0x41u, 0x42u, 0x43u}};
            const std::array<std::uint8_t, 8> iol{{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}};
            CHECK(writeRtlIolMailbox(rtlBus, false, 1u, 0u, rtl, iol, S06ExecutionPolicy::SafeHardwareWrite) == 0);
            // mc=1, ch=0 -> slot = 3 -> 0x8003101F (RTL) and 0x8003121F (ARL IOL)
            std::vector<std::uint64_t> wrs;
            for (std::size_t i = 0; i < rtlBus.msrOps.size(); ++i) {
                if (rtlBus.msrOps[i].write) wrs.push_back(rtlBus.msrOps[i].value);
            }
            CHECK(wrs.size() == 2u);
            CHECK((wrs[0] >> 32u) == 0x8003101Fu && (wrs[0] & 0xFFFFFFFFULL) == 0x43424140ULL);
            CHECK((wrs[1] >> 32u) == 0x8003121Fu && (wrs[1] & 0xFFFFFFFFULL) == 0x87654321ULL);

            rtlBus.msrOps.clear();
            CHECK(writeRtlIolMailbox(rtlBus, true, 1u, 1u, rtl, iol, S06ExecutionPolicy::SafeHardwareWrite) == 0);
            // mc=1, ch=1 -> slot = 4 -> 0x8004101F (RTL) and 0x8004111F (NVL IOL)
            wrs.clear();
            for (std::size_t i = 0; i < rtlBus.msrOps.size(); ++i) {
                if (rtlBus.msrOps[i].write) wrs.push_back(rtlBus.msrOps[i].value);
            }
            CHECK(wrs.size() == 2u);
            CHECK((wrs[0] >> 32u) == 0x8004101Fu && (wrs[1] >> 32u) == 0x8004111Fu);

            std::array<std::uint8_t, 8> badIol = iol;
            badIol[3] = 16u;
            CHECK(writeRtlIolMailbox(rtlBus, false, 0u, 0u, rtl, badIol, S06ExecutionPolicy::SafeHardwareWrite) == -ERANGE);
        }
    }

    // GNR-SP get_actual_timing formulas & RTL/IOL/IOCOMP reads
    {
        CHECK(computeGnrActualTiming("T_CL", 20u, 2) == 40u);
        CHECK(computeGnrActualTiming("T_RCD_WR", 21u, 2) == 42u);
        CHECK(computeGnrActualTiming("T_RCD_RD", 22u, 2) == 44u);
        CHECK(computeGnrActualTiming("T_RAS", 30u, 2) == 60u);
        CHECK(computeGnrActualTiming("T_RP", 20u, 2) == 42u);
        CHECK(computeGnrActualTiming("T_RTP", 12u, 2) == 10u);
        CHECK(computeGnrActualTiming("T_FAW", 32u, 2) == 36u);
        CHECK(computeGnrActualTiming("T_RRD_L", 8u, 2) == 10u);
        CHECK(computeGnrActualTiming("T_RRD_S", 6u, 2) == 8u);
        CHECK(computeGnrActualTiming("CMD_RATE", 99u, 2) == 2u);
        CHECK(computeGnrActualTiming("T_RFC", 295u, 2) == 295u);

        MockLowLevelBus gnrBus;
        const std::uint64_t mcBar = 0x80000000ULL;
        for (std::uint64_t i = 0; i < 4u; ++i) {
            gnrBus.mem[mcBar + 0x3F10u + 4u * i] = 0x10u + i;
            gnrBus.mem[mcBar + 0x3F30u + 4u * i] = 0x20u + i;
            gnrBus.mem[mcBar + 0x3F40u + 4u * i] = 0x30u + i;
        }
        GnrChannelTrainingRegs tr;
        CHECK(readGnrChannelTrainingRegs(gnrBus, mcBar, tr) == 0);
        CHECK(tr.rtl[3] == 0x13u && tr.iol[2] == 0x22u && tr.iocomp[1] == 0x31u);
    }

    // SPR-WS (06_8F) read-only IMC topology via uncore UBOX 8086:3251 ({fe,7e,3e,1e}:00.1)
    {
        auto pciKey = [](unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) -> std::uint64_t {
            return (static_cast<std::uint64_t>(bus) << 24u) |
                   (static_cast<std::uint64_t>(dev) << 19u) |
                   (static_cast<std::uint64_t>(fn) << 16u) | off;
        };

        MockLowLevelBus sprBus;
        sprBus.pci[pciKey(0xFEu, 0u, 1u, 0x00u)] = 0x32518086u;
        sprBus.pci[pciKey(0xFEu, 0u, 1u, 0xD0u)] = 0x000001BFu; // -> 0xDF800000
        sprBus.pci[pciKey(0xFEu, 0u, 1u, 0xD8u)] = 0x805FE280u; // MC0: 0xDFA80000
        sprBus.pci[pciKey(0xFEu, 0u, 1u, 0xDCu)] = 0x806FE300u; // MC1: 0xDFB00000 (empty/gated)
        sprBus.pci[pciKey(0xFEu, 0u, 1u, 0xE0u)] = 0x807FE380u; // MC2: 0xDFB80000
        sprBus.pci[pciKey(0xFEu, 0u, 1u, 0xE4u)] = 0x808FE400u; // MC3: 0xDFC00000 (empty/gated)

        // Live golden W790/SPR-WS vectors: MC0 1R, MC1 gated, MC2 2R, MC3 gated
        sprBus.mem[0xDFA80000ULL + 0x2080Cu] = 0x00028091u; // Ch0 Dimm0: pop=1, 1R
        sprBus.mem[0xDFA80000ULL + 0x20810u] = 0x00030000u; // Ch0 Dimm1: empty
        sprBus.mem[0xDFA80000ULL + 0x2880Cu] = 0x0003000Cu; // Ch1 Dimm0: empty
        sprBus.mem[0xDFA80000ULL + 0x20EF8u] = 0x00300F0Du; // MCMTR: close_pg=1, ecc=1, normal=1
        sprBus.mem[0xDFB00000ULL + 0x2080Cu] = 0xFFFFFFFFu;
        sprBus.mem[0xDFB00000ULL + 0x20EF8u] = 0xFFFFFFFFu; // Clock-gated
        sprBus.mem[0xDFB80000ULL + 0x2080Cu] = 0x00009190u; // Ch0 Dimm0: pop=1, 2R
        sprBus.mem[0xDFB80000ULL + 0x20810u] = 0x00030000u;
        sprBus.mem[0xDFB80000ULL + 0x2880Cu] = 0x0003000Cu;
        sprBus.mem[0xDFB80000ULL + 0x20EF8u] = 0x00300F0Du;
        sprBus.mem[0xDFC00000ULL + 0x2080Cu] = 0xFFFFFFFFu;
        sprBus.mem[0xDFC00000ULL + 0x20EF8u] = 0xFFFFFFFFu; // Clock-gated

        SprImcTopology topo;
        CHECK(readSprImcTopology(sprBus, topo) == 0);
        CHECK(sprBus.memWrites.empty()); // Strictly read-only
        CHECK(topo.uboxBus == 0xFEu && topo.uboxPciId == 0x32518086u);
        CHECK(topo.mmioBase == 0xDF800000ULL);
        CHECK(topo.eccEnabled);
        CHECK(topo.mcs[0].enabled && !topo.mcs[0].clockGated && topo.mcs[0].memBar == 0xDFA80000ULL);
        CHECK(topo.mcs[0].closePage && topo.mcs[0].eccEnabled && topo.mcs[0].normalMode);
        CHECK(topo.mcs[1].enabled && topo.mcs[1].clockGated && topo.mcs[1].memBar == 0xDFB00000ULL);
        CHECK(topo.mcs[2].enabled && !topo.mcs[2].clockGated && topo.mcs[2].memBar == 0xDFB80000ULL);
        CHECK(topo.mcs[3].enabled && topo.mcs[3].clockGated && topo.mcs[3].memBar == 0xDFC00000ULL);
        CHECK(topo.populatedDimms.size() == 2u);
        CHECK(topo.populatedDimms[0].mc == 0u && topo.populatedDimms[0].channel == 0u &&
              topo.populatedDimms[0].slot == 0u && topo.populatedDimms[0].ranks == 1u &&
              topo.populatedDimms[0].dimmmtrRaw == 0x00028091u);
        CHECK(topo.populatedDimms[1].mc == 2u && topo.populatedDimms[1].channel == 0u &&
              topo.populatedDimms[1].slot == 0u && topo.populatedDimms[1].ranks == 2u &&
              topo.populatedDimms[1].dimmmtrRaw == 0x00009190u);

        // Alternate uncore bus 0x7E + disabled MEM3_BAR + Ch1 populated slot
        MockLowLevelBus sprBus7e;
        sprBus7e.pci[pciKey(0x7Eu, 0u, 1u, 0x00u)] = 0x32518086u;
        sprBus7e.pci[pciKey(0x7Eu, 0u, 1u, 0xD0u)] = 0x000001BFu;
        sprBus7e.pci[pciKey(0x7Eu, 0u, 1u, 0xD8u)] = 0x805FE280u;
        sprBus7e.pci[pciKey(0x7Eu, 0u, 1u, 0xE4u)] = 0x008FE400u; // bit 31 = 0 -> disabled
        sprBus7e.mem[0xDFA80000ULL + 0x20EF8u] = 0x00300F09u;     // ecc_en=0
        sprBus7e.mem[0xDFA80000ULL + 0x28810u] = 0x0000A190u;     // Ch1 Slot1: pop=1, [13:12]=2 -> 3R
        SprImcTopology topo7e;
        CHECK(readSprImcTopology(sprBus7e, topo7e) == 0);
        CHECK(topo7e.uboxBus == 0x7Eu && !topo7e.eccEnabled && !topo7e.mcs[3].enabled);
        CHECK(topo7e.populatedDimms.size() == 1u && topo7e.populatedDimms[0].channel == 1u &&
              topo7e.populatedDimms[0].slot == 1u && topo7e.populatedDimms[0].ranks == 3u);

        // Missing UBOX 8086:3251 -> -ENODEV
        MockLowLevelBus emptyBus;
        SprImcTopology emptyTopo;
        CHECK(readSprImcTopology(emptyBus, emptyTopo) == -ENODEV);
    }

    // R8 Delta #6 & H17: Hidden DRAM Tuners
    {
        CHECK(normalizeDramTunerPath("mrcreg\\adl\\reg1.txt", S06ExecutionPolicy::SafeHardwareWrite) == "mrcreg/adl/reg1.txt");
        CHECK(normalizeDramTunerPath("mrcreg\\rkl\\reg2.txt", S06ExecutionPolicy::SafeHardwareWrite) == "mrcreg/rkl/reg2.txt");
        CHECK(normalizeDramTunerPath("mrcreg\\adl\\reg1.txt", S06ExecutionPolicy::FaithfulElfReplay) == "mrcreg\\adl\\reg1.txt");
        std::string norm;
        CHECK(normalizeDramTunerPathChecked("..\\secret.txt", S06ExecutionPolicy::SafeHardwareWrite, norm) == -EINVAL);
        CHECK(normalizeDramTunerPathChecked("mrcreg\\..\\reg.txt", S06ExecutionPolicy::SafeHardwareWrite, norm) == -EINVAL);
        CHECK(normalizeDramTunerPathChecked("/etc/passwd", S06ExecutionPolicy::SafeHardwareWrite, norm) == -EINVAL);
        CHECK(normalizeDramTunerPathChecked("C:\\Windows\\win.ini", S06ExecutionPolicy::SafeHardwareWrite, norm) == -EINVAL);

        std::vector<MrcRegDefineEntry> defs;
        CHECK(parseMrcRegDefines("#define DDRPHY_COMP 0x100\n#define VREF_CH0 42\n", defs) == 0);
        CHECK(defs.size() == 2u && defs[0].name == "DDRPHY_COMP" && defs[0].value == 0x100u && defs[1].value == 42u);
        // Exact 64-bit boundary acceptance and overflow (-ERANGE) rejection
        CHECK(parseMrcRegDefines("#define MAX_HEX 0xFFFFFFFFFFFFFFFF\n#define MAX_DEC 18446744073709551615\n", defs) == 0);
        CHECK(defs.size() == 2u && defs[0].value == 0xFFFFFFFFFFFFFFFFULL && defs[1].value == 0xFFFFFFFFFFFFFFFFULL);
        CHECK(parseMrcRegDefines("#define OVER_HEX 0x10000000000000000\n", defs) == -ERANGE && defs.empty());
        CHECK(parseMrcRegDefines("#define OVER_DEC 18446744073709551616\n", defs) == -ERANGE && defs.empty());
        CHECK(parseMrcRegDefines("#define HUGE_DEC 99999999999999999999999\n", defs) == -ERANGE && defs.empty());

        const auto &deltas = gnrSpR8TunerStringDeltas();
        CHECK(deltas.size() == 4u);
        CHECK(std::string(deltas[0].newR8Label) == "PDM_CURRENT_STATE_RANK3" && deltas[0].occurrences == 3u);
        CHECK(std::string(deltas[1].newR8Label) == "Rxbias RX Xtalk gain enable (RXBIAS_RX_XTALK_GMCTRL)");
        CHECK(std::string(deltas[2].newR8Label) == "LDO per nibble delay conrol (LDO_DLY_CTRL)");
        CHECK(std::string(deltas[3].newR8Label) == "DFE nbias VOC trim (DFE_NBIAS_VOC_TRIM)");
        CHECK(gnrDramTunerTabNames().size() == 6u && gnrDramTunerTabNames()[0] == "DDRINTF");
        CHECK(nvlDramTunerTabNames().size() == 4u);
    }
}

// ============================================================================
// Group 7: Modular Registry r84S06Actions() (All 12 Actions)
// ============================================================================
void testGroup7RegistryActions() {
    // Compile-time ABI pin matching gui/core/board_panel.cpp::findR8PanelAction:
    //   using RegistryFn = PanelActionTable (*)();
    PanelActionTable (*const registryFn)() = &r84S06Actions;
    const PanelActionTable tbl = registryFn();
    CHECK(tbl.entries != nullptr && tbl.count == 12u);

    auto invoke = [&](const std::string &board, const std::string &name,
                      const std::string &jsonInputs,
                      const std::map<std::string, std::string> *edits = nullptr) -> BoardPanelResult {
        const PanelAction *act = findPanelActionInTable(tbl, board, name);
        CHECK(act != nullptr && act->decode != nullptr);
        const auto root = capture_json::Parser(jsonInputs).parse();
        BoardPanelResult res;
        res.board = board;
        res.action = name;
        act->decode(root, res, edits);
        return res;
    };

    auto fieldVal = [](const BoardPanelResult &r, const std::string &ctrl) -> std::string {
        for (std::size_t i = 0; i < r.fields.size(); ++i) {
            if (r.fields[i].control == ctrl) return r.fields[i].raw;
        }
        return std::string();
    };

    // 1. global / s06-route-dispatch (read-only)
    {
        const auto r = invoke("global", "s06-route-dispatch",
                              "{\"policy\":\"replay\",\"mainwindow_action\":\"actionDDR5_PMIC\","
                              "\"is_amd_14a4\":true,\"pmic_bus2_addrs\":[144],\"pmic_bus1_addrs\":[148]}");
        CHECK(fieldVal(r, "h10_bus2_double_probe") == "1");
        bool threw = false;
        std::map<std::string, std::string> badEdit{{"x", "1"}};
        try { (void)invoke("global", "s06-route-dispatch", "{}", &badEdit); }
        catch (const std::invalid_argument &) { threw = true; }
        CHECK(threw);
    }

    // 2. global / s06-ddr5-spd-decode (read-only)
    {
        const auto r = invoke("global", "s06-ddr5-spd-decode",
                              "{\"policy\":\"safe\",\"bin_size\":1104,\"xmp_name\":\"XMP;1\"}");
        CHECK(fieldVal(r, "bin_status") == "0");
    }

    // 3. global / s06-ddr5-spd-write-plan (editable)
    {
        std::map<std::string, std::string> edits{{"confirm_write", "1"}};
        const auto r = invoke("global", "s06-ddr5-spd-write-plan",
                              "{\"policy\":\"safe\",\"bios_wp_locked\":true,\"confirm_write\":false}", &edits);
        CHECK(fieldVal(r, "error") == std::to_string(-EACCES));
        CHECK(fieldVal(r, "bytes_written") == "0");
    }

    // 4. global / s06-pmic-telemetry (read-only)
    {
        const auto r = invoke("global", "s06-pmic-telemetry",
                              "{\"policy\":\"safe\",\"r1a\":170,\"r1b\":84,\"ren_hack\":true}");
        CHECK(fieldVal(r, "swa_mv") == "1750");
        CHECK(fieldVal(r, "r1b_after") == "0x16");
    }

    // 5. global / s06-pmic-apply (editable)
    {
        std::map<std::string, std::string> edits{{"swa_mv", "700"}};
        const auto r = invoke("global", "s06-pmic-apply",
                              "{\"policy\":\"safe\",\"request_hard_reset_cf9\":false,\"maxout_all_limits\":true}", &edits);
        CHECK(fieldVal(r, "ec_pmic2_rc") == std::to_string(-ERANGE));
        CHECK(fieldVal(r, "cf9_io_writes") == "0");
        CHECK(fieldVal(r, "maxout_rc") == std::to_string(-EPERM));
    }

    // 6. global / s06-ddr5-ckd (editable)
    {
        std::map<std::string, std::string> edits{{"rw00", "90"}};
        const auto r = invoke("global", "s06-ddr5-ckd", "{\"addr\":176,\"regs\":[1,2,3]}", &edits);
        CHECK(fieldVal(r, "rw00") == "0x5A");
    }

    // 7. global / s06-ddr5-rcd (editable)
    {
        std::map<std::string, std::string> edits{{"rw04", "255"}};
        const auto r = invoke("global", "s06-ddr5-rcd", "{\"policy\":\"safe\",\"addr\":176}", &edits);
        CHECK(fieldVal(r, "rw04_guard") == "0x00");
    }

    // 8. global / s06-dimm-flex (editable)
    {
        std::map<std::string, std::string> edits{{"l1_c", "42"}, {"l2_c", "58"}};
        const auto r = invoke("global", "s06-dimm-flex",
                              "{\"gen\":\"arl\",\"board_product\":\"ROG STRIX Z890\",\"raw_level\":2}", &edits);
        CHECK(fieldVal(r, "temp_ec_reg") == "0x05");
        CHECK(fieldVal(r, "active_level") == "3");
        CHECK(fieldVal(r, "thresholds") == "42/58");
    }

    // 9. nvl / s06-nvl-memtime (editable)
    {
        const auto r = invoke("nvl", "s06-nvl-memtime",
                              "{\"policy\":\"safe\",\"cr_raw\":0,\"mchbar_e088\":256,\"ui_index\":61}");
        CHECK(fieldVal(r, "trppb_skipped") == "1" && fieldVal(r, "msr_writes") == "0");
        CHECK(fieldVal(r, "odt_matrix") == "1");
    }

    // 10. arl / s06-arl-memtime (editable)
    {
        std::map<std::string, std::string> edits{{"trdpden", "677"}};
        const auto r = invoke("arl", "s06-arl-memtime",
                              "{\"mchbar_e088\":16777216,\"write_rtl_iol\":true}", &edits);
        CHECK(fieldVal(r, "odt_matrix") == "1" && fieldVal(r, "trdpden") == "677");
        const auto rg = invoke("arl", "s06-arl-memtime",
                               "{\"mchbar_e088\":16777216,\"geardown\":true,\"trdpden\":35}");
        CHECK(fieldVal(rg, "trdpden") == "18");
    }

    // 11. global / s06-gnr-memtime (read-only)
    {
        const auto r = invoke("global", "s06-gnr-memtime",
                              "{\"cmd_rate\":2,\"raw_t_cl\":20,\"raw_t_rp\":20,\"raw_t_rtp\":12,\"raw_t_faw\":32}");
        CHECK(r.fields[0].display == "40" && r.fields[1].display == "42");
        CHECK(r.fields[2].display == "10" && r.fields[3].display == "36");
    }

    // 12. global / s06-dram-tuners (read-only)
    {
        const auto r = invoke("global", "s06-dram-tuners",
                              "{\"policy\":\"safe\",\"reg_path\":\"mrcreg\\\\adl\\\\reg1.txt\"}");
        CHECK(r.fields[0].display == "mrcreg/adl/reg1.txt");
    }
}

// ============================================================================
// Group 8: Differential Mutation-Verification Guards (Safe vs Mutated/Replay)
// ============================================================================
void testGroup8MutationVerification() {
    // Each check below verifies that our guard predicate FAILS on the unguarded/mutated
    // behavior (FaithfulElfReplay) and PASSES on the intact SafeHardwareWrite tree.

    // M1 (H01): Guard rejects physical write to 0x5DA4 without MCHBAR base.
    auto checkH01Guard = [](S06ExecutionPolicy pol) -> bool {
        MockLowLevelBus bus;
        bus.simulateNvlSagv = true;
        bus.sagvMchbar = 0x00000002FEDC0000ULL;
        NvlSagvConfig cfg;
        cfg.mchbar = bus.sagvMchbar;
        std::uint8_t pt = 0u;
        if (readDynamicFreqSagv(bus, cfg, pol, pt) != 0) return false;
        for (std::size_t i = 0; i < bus.memWrites.size(); ++i) {
            if (bus.memWrites[i].phys < cfg.mchbar) return false;
        }
        return true;
    };
    CHECK(!checkH01Guard(S06ExecutionPolicy::FaithfulElfReplay)); // Mutated/legacy fails guard!
    CHECK(checkH01Guard(S06ExecutionPolicy::SafeHardwareWrite));  // Intact tree passes!

    // M2 (H02): Guard rejects any EEPROM write when BIOS SPD write-protect is locked.
    auto checkH02Guard = [](S06ExecutionPolicy pol) -> bool {
        MockSpd5118 spd;
        spd.biosWpLocked = true;
        SpdWriteOptions o;
        o.policy = pol;
        o.confirmWrite = true;
        const auto rep = writeDdr5SpdImage(spd, 0xA0u, makeValidDdr5SpdFixture(true, false), o);
        return rep.error == -EACCES && spd.nvmWriteCount == 0u;
    };
    CHECK(!checkH02Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH02Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M3 (H04): Guard rejects clobbering XMP User 1 CRC on non-EXPO DIMM.
    auto checkH04Guard = [](S06ExecutionPolicy pol) -> bool {
        Ddr5SpdImage img = makeValidDdr5SpdFixture(true, false);
        updateDdr5SpdCrcs(img, pol, false);
        const std::vector<std::uint8_t> bytes(img.eeprom.begin(), img.eeprom.end());
        const SpdSnapshot s = decodeSpd(bytes);
        return s.error == 0 && s.crcValid && s.xmp.userProfiles[0].crc.valid;
    };
    CHECK(!checkH04Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH04Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M4 (H06): Guard rejects R1A -> R1B register clobber during PMIC telemetry poll.
    auto checkH06Guard = [](S06ExecutionPolicy pol) -> bool {
        MockSmbus smb;
        smb.setReg(0x90u, 0x1Au, 0xAAu);
        smb.setReg(0x90u, 0x1Bu, 0x54u);
        PmicTelemetry tel;
        if (readPmicTelemetry(smb, 0x90u, pol, tel) != 0) return false;
        return smb.getReg(0x90u, 0x1Bu) == 0x16u;
    };
    CHECK(!checkH06Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH06Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M5 (H08): Guard rejects <800 mV EC_PMIC2 setpoint with 0 EC writes.
    auto checkH08Guard = [](S06ExecutionPolicy pol) -> bool {
        MockEc ec;
        MockLowLevelBus bus;
        EcPmic2ApplyRequest req;
        req.swaMv = 700u;
        const int rc = applyEcPmic2(ec, bus, req, pol);
        return rc == -ERANGE && ec.writes.empty();
    };
    CHECK(!checkH08Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH08Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M6 (H09): Guard rejects unconfirmed 10-register maxout_all_limits.
    auto checkH09Guard = [](S06ExecutionPolicy pol) -> bool {
        MockSmbus smb;
        smb.setReg(0x90u, 0x1Au, 0x00u);
        const int rc = executePmicMaxoutAllLimits(smb, 0x90u, false, pol);
        return rc == -EPERM && smb.ops.empty();
    };
    CHECK(!checkH09Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH09Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M7 (H14): Guard rejects empty RCD DWORD write before sending non-Stop frame.
    auto checkH14Guard = [](S06ExecutionPolicy pol) -> bool {
        MockRcdSmbus rcd;
        rcd.presentRcds.insert(0xB0u);
        const int rc = writeRcdDword(rcd, 0xB0u, 0u, 0u, 0x10u, nullptr, 0u, pol);
        return rc == -EINVAL && rcd.ops.empty() && !rcd.h14MissingStopSeen;
    };
    CHECK(!checkH14Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH14Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M8 (H17): Guard normalizes Windows backslashes and rejects ".." traversal.
    auto checkH17Guard = [](S06ExecutionPolicy pol) -> bool {
        const std::string p1 = normalizeDramTunerPath("mrcreg\\adl\\reg1.txt", pol);
        std::string p2;
        const int travRc = normalizeDramTunerPathChecked("..\\secret", pol, p2);
        return p1 == "mrcreg/adl/reg1.txt" && travRc == -EINVAL;
    };
    CHECK(!checkH17Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH17Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M9 (H03): Guard refuses blind MR0..63 blast and enforces tWR > 0 delay.
    auto checkH03Guard = [](S06ExecutionPolicy pol) -> bool {
        MockSpd5118 spd;
        SpdWriteOptions o;
        o.policy = pol;
        o.confirmWrite = true;
        o.eepromTwrUs = 5000u;
        const auto rep = writeDdr5SpdImage(spd, 0xA0u, makeValidDdr5SpdFixture(true, false), o);
        return rep.error == 0 && rep.hubMrRegsBlasted == 0u && spd.clk.nowUs() == 1024ULL * 5000ULL;
    };
    CHECK(!checkH03Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH03Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M10 (H05): Guard detects SPD write-enable accurately even when MR11 != 0.
    auto checkH05Guard = [](S06ExecutionPolicy pol) -> bool {
        MockSpd5118 spd;
        spd.mr11 = 5u;
        bool en = false;
        return checkSpd5118WriteEnabled(spd, 0xA0u, pol, en) == 0 && en && spd.mr11 == 5u;
    };
    CHECK(!checkH05Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH05Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M11 (H07): Guard rejects unconfirmed 0xCF9 hard reset with -EPERM & 0 I/O writes.
    auto checkH07Guard = [](S06ExecutionPolicy pol) -> bool {
        MockEc ec;
        MockLowLevelBus bus;
        EcPmic2ApplyRequest req;
        req.requestHardResetCf9 = true;
        req.allowHardReset = false;
        req.hardResetConfirmed = false;
        const int rc = applyEcPmic2(ec, bus, req, pol);
        return rc == -EPERM && bus.ioWrites.empty() && ec.writes.empty();
    };
    CHECK(!checkH07Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH07Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M12 (H10): Guard probes bus=1 independently on Storm/Shimada actionDDR5_PMIC.
    auto checkH10Guard = [](S06ExecutionPolicy pol) -> bool {
        S06PlatformContext c;
        c.isAmd14a4 = true;
        c.pmicBus2Addrs = {0x90u};
        c.pmicBus1Addrs = {0x94u};
        const auto r = resolveS06MainWindowRoute(c, "actionDDR5_PMIC", pol);
        return r.windows.size() == 2u && r.windows[1].probedAddrs == c.pmicBus1Addrs && !r.bus2DoubleProbeWitnessed;
    };
    CHECK(!checkH10Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH10Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M13 (H11): Guard isolates Window 2 temperature bank and close state on pmic_amd.
    auto checkH11Guard = [](S06ExecutionPolicy pol) -> bool {
        MockSmbus smb;
        smb.setReg(0x90u, 0x33u, 0x20u); // 85C
        smb.setReg(0x94u, 0x33u, 0xC0u); // 135C
        AmdPmicDualBankController ctrl(pol);
        ctrl.configureWindow(0u, {0x90u}, false);
        ctrl.configureWindow(1u, {0x94u}, false);
        ctrl.setTelemetryEnabled(0u, true);
        ctrl.setTelemetryEnabled(1u, true);
        (void)ctrl.runTelemetryWorkerPass(0u, smb);
        (void)ctrl.runTelemetryWorkerPass(1u, smb);
        bool alias = false;
        const auto t1 = ctrl.displayedTemperatures(1u, &alias);
        ctrl.closeWindow(0u);
        return !alias && t1.size() == 1u && t1[0] == "135C" && ctrl.isTelemetryEnabled(1u);
    };
    CHECK(!checkH11Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH11Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M14 (H16): Guard polls MSR 0x150 busy bit after ARL timing write.
    auto checkH16Guard = [](S06ExecutionPolicy pol) -> bool {
        MockLowLevelBus bus;
        bus.msrForceBusyOnWriteOnly = true;
        bool sk = false;
        return writeTimingMailbox(bus, false, 0u, 1u, 0u, 0, 0xFFu, 10u, pol, sk, 5u) == -ETIMEDOUT;
    };
    CHECK(!checkH16Guard(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkH16Guard(S06ExecutionPolicy::SafeHardwareWrite));

    // M15 (P0 VRM Safety): discoverDdr5RcdAddresses MUST emit 0 SMBus writes under SafeHardwareWrite.
    auto checkRcdDiscoverZeroWrite = [](S06ExecutionPolicy pol) -> bool {
        MockRcdSmbus rcd;
        rcd.presentRcds.insert(0xBCu);
        rcd.presentRcds.insert(0xBEu);
        rcd.ops.clear();
        const auto found = discoverDdr5RcdAddresses(rcd, pol);
        return found.size() == 2u && rcd.ops.empty();
    };
    CHECK(!checkRcdDiscoverZeroWrite(S06ExecutionPolicy::FaithfulElfReplay));
    CHECK(checkRcdDiscoverZeroWrite(S06ExecutionPolicy::SafeHardwareWrite));
}

} // namespace

int main() {
    testGroup1InventoryAndRouting();
    testGroup2Ddr5Spd();
    testGroup3PmicAndEcPmic2();
    testGroup4CkdAndRcd();
    testGroup5DimmFlex();
    testGroup6MemTimeAndTuners();
    testGroup7RegistryActions();
    testGroup8MutationVerification();

    std::cout << "r84-s06 ddr5-mem core: 8 scenario groups, "
              << gAssertions << " assertions passed\n";
    return 0;
}
