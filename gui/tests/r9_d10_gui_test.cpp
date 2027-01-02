// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d10_ddr5_mem_widget.h"
#include "core/r9_parity_catalog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest/QtTest>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

class VirtualClock final : public R8Clock {
public:
    std::uint64_t now = 0u;
    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        now += us;
        return 0;
    }
};

struct IoWriteRec {
    std::uint16_t port;
    int width;
    std::uint32_t value;
};

struct MemWriteRec {
    std::uint64_t phys;
    int width;
    std::uint64_t value;
};

class MockLowLevel final : public R8LowLevelBus {
public:
    VirtualClock clk;
    unsigned totalOps = 0u;

    std::map<std::uint64_t, std::uint64_t> mem;
    std::map<std::uint16_t, std::uint32_t> io;
    std::map<std::uint64_t, std::uint32_t> pci;
    std::map<std::uint32_t, std::uint64_t> msr;

    std::vector<IoWriteRec> ioWrites;
    std::vector<std::uint32_t> cf9Writes;
    std::vector<MemWriteRec> memWrites;
    unsigned memReadCount = 0u;
    unsigned pci48ReadCount = 0u;
    unsigned msrWriteCount = 0u;

    // AMD UMC SMN (0xe0/0xe4) simulator & CPUID vendor/leaf-1 control
    bool amdCpuid = false;
    bool intelCpuid = false;
    std::uint32_t cpuidLeaf1Eax = 0u;
    std::uint32_t smnIndex = 0u;
    std::map<std::uint32_t, std::uint32_t> smnRegs;
    unsigned smnE4Writes = 0u;
    unsigned intelEfa0Touches = 0u;
    unsigned w790Smb0780Touches = 0u;

    // Intel PCH SMBus + SPD5118 simulator @ 0xEFA0
    bool simPchSpd = false;
    std::uint64_t pchBase = 0xEFA0u;
    bool spdBiosWpLocked = false;
    std::uint8_t pchLastCmd = 0u;
    std::uint8_t pchLastD0 = 0u;
    std::uint8_t spdMr11 = 0u;
    std::array<std::uint8_t, 64> spdMr;
    std::array<std::uint8_t, 1024> spdNvm;
    unsigned spdNvmWrites = 0u;

    // NVL SAGV / MSR 0x150 simulator
    bool simSagv = false;
    std::uint64_t sagvMchbar = 0u;
    std::uint8_t sagvPoint = 0u;
    std::map<std::uint16_t, std::uint32_t> ocmbRegs; // (target << 8) | reg
    std::uint16_t lastOcmbKey = 0u;
    std::uint64_t msrPayload = 0u;

    MockLowLevel() {
        spdMr.fill(0u);
        spdNvm.fill(0u);
    }

    int checkpoint() const override { return 0; }

    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        (void)width;
        ++totalOps;
        if (port >= 0xEFA0u && port < 0xEFB0u) ++intelEfa0Touches;
        if (port >= 0x0780u && port < 0x0790u) ++w790Smb0780Touches;
        if (simPchSpd && port >= pchBase && port < pchBase + 0x10u) {
            out = handlePchRead(static_cast<std::uint8_t>(port - pchBase));
            return 0;
        }
        const auto it = io.find(port);
        out = (it != io.end()) ? it->second : 0u;
        return 0;
    }

    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        ++totalOps;
        if (port >= 0xEFA0u && port < 0xEFB0u) ++intelEfa0Touches;
        if (port >= 0x0780u && port < 0x0790u) ++w790Smb0780Touches;
        IoWriteRec rec;
        rec.port = port;
        rec.width = width;
        rec.value = value;
        ioWrites.push_back(rec);
        io[port] = value;
        if (port == 0x0CF9u) {
            cf9Writes.push_back(value);
        }
        if (simPchSpd && port >= pchBase && port < pchBase + 0x10u) {
            handlePchWrite(static_cast<std::uint8_t>(port - pchBase),
                           static_cast<std::uint8_t>(value & 0xFFu));
        }
        return 0;
    }

    int ecRead(std::uint8_t, std::uint8_t &out) override {
        ++totalOps;
        out = 0u;
        return 0;
    }

    int ecWrite(std::uint8_t, std::uint8_t) override {
        ++totalOps;
        return 0;
    }

    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        (void)width;
        ++totalOps;
        ++memReadCount;
        if (simSagv && phys == sagvMchbar + 0x5DA4u) {
            out = 0x00000022ULL;
            return 0;
        }
        if (simSagv && phys == sagvMchbar + 0x5DA0u) {
            out = sagvPoint;
            return 0;
        }
        const auto it = mem.find(phys);
        out = (it != mem.end()) ? it->second : 0u;
        return 0;
    }

    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        ++totalOps;
        MemWriteRec rec;
        rec.phys = phys;
        rec.width = width;
        rec.value = value;
        memWrites.push_back(rec);
        mem[phys] = value;
        if (simSagv && phys == sagvMchbar + 0x5DA4u) {
            if ((value & 0xFFFFFFFFULL) == 0x80000122ULL) {
                sagvPoint = static_cast<std::uint8_t>(mem[sagvMchbar + 0x5DA0u] & 0xFFu);
            }
        }
        return 0;
    }

    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        (void)width;
        ++totalOps;
        if (bus == 0u && dev == 0u && fn == 0u && (off == 0x48u || off == 0x4Cu)) {
            ++pci48ReadCount;
        }
        if (bus == 0u && dev == 0u && fn == 0u && off == 0xE4u) {
            const auto it = smnRegs.find(smnIndex);
            out = (it != smnRegs.end()) ? it->second : 0xFFFFFFFFu;
            return 0;
        }
        const std::uint64_t key =
            (static_cast<std::uint64_t>(bus) << 24u) |
            (static_cast<std::uint64_t>(dev) << 19u) |
            (static_cast<std::uint64_t>(fn) << 16u) | off;
        const auto it = pci.find(key);
        out = (it != pci.end()) ? it->second : 0u;
        return 0;
    }

    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        (void)width;
        ++totalOps;
        if (bus == 0u && dev == 0u && fn == 0u && off == 0xE0u) {
            smnIndex = value;
        } else if (bus == 0u && dev == 0u && fn == 0u && off == 0xE4u) {
            ++smnE4Writes;
        }
        return 0;
    }

    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        ++totalOps;
        if (reg == 0x150u) {
            out = msrPayload & 0x7FFFFFFFFFFFFFFFULL;
            return 0;
        }
        const auto it = msr.find(reg);
        out = (it != msr.end()) ? it->second : 0u;
        return 0;
    }

    int msrWrite(unsigned, std::uint32_t reg, std::uint64_t value) override {
        ++totalOps;
        ++msrWriteCount;
        msr[reg] = value;
        if (reg == 0x150u) {
            const std::uint32_t hi = static_cast<std::uint32_t>(value >> 32u);
            const std::uint8_t op = static_cast<std::uint8_t>(hi & 0xFFu);
            const std::uint8_t mbReg = static_cast<std::uint8_t>((hi >> 8u) & 0xFFu);
            const std::uint8_t target = static_cast<std::uint8_t>((hi >> 16u) & 0xFFu);
            lastOcmbKey = static_cast<std::uint16_t>((static_cast<unsigned>(target) << 8u) | mbReg);
            if (op == 0x1Eu) {
                const auto it = ocmbRegs.find(lastOcmbKey);
                msrPayload = (it != ocmbRegs.end()) ? static_cast<std::uint64_t>(it->second) : msrPayload;
            } else if (op == 0x1Fu) {
                ocmbRegs[lastOcmbKey] = static_cast<std::uint32_t>(value & 0xFFFFFFFFULL);
                msrPayload = value & 0xFFFFFFFFULL;
            }
        }
        return 0;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++totalOps;
        CpuIdReply r;
        if (amdCpuid && leaf == 0x00000000u) {
            r.words[0] = 0x00000010u;
            r.words[1] = 0x68747541u; // "Auth"
            r.words[3] = 0x69746e65u; // "enti"
            r.words[2] = 0x444d4163u; // "cAMD"
        } else if (intelCpuid && leaf == 0x00000000u) {
            r.words[0] = 0x00000020u;
            r.words[1] = 0x756e6547u; // "Genu"
            r.words[3] = 0x49656e69u; // "ineI"
            r.words[2] = 0x6c65746eu; // "ntel"
        } else if (leaf == 0x00000001u && cpuidLeaf1Eax != 0u) {
            r.words[0] = cpuidLeaf1Eax;
        }
        return r;
    }

    R8Clock &clock() override { return clk; }

private:
    std::uint8_t handlePchRead(std::uint8_t off) const {
        if (off == 0x00u) return 0x02u; // INTR complete
        if (off == 0x05u) {
            if ((pchLastCmd & 0x80u) != 0u) {
                const std::size_t idx =
                    static_cast<std::size_t>(spdMr11 & 0x07u) * 128u +
                    static_cast<std::size_t>(pchLastCmd & 0x7Fu);
                return (idx < spdNvm.size()) ? spdNvm[idx] : 0u;
            }
            if (pchLastCmd == 0x0Bu) return spdMr11;
            return (pchLastCmd < spdMr.size()) ? spdMr[pchLastCmd] : 0u;
        }
        return 0u;
    }

    void handlePchWrite(std::uint8_t off, std::uint8_t val) {
        if (off == 0x03u) pchLastCmd = val;
        else if (off == 0x05u) pchLastD0 = val;
        else if (off == 0x02u && val == 0x50u) {
            if (spdBiosWpLocked) return;
            if ((pchLastCmd & 0x80u) != 0u) {
                const std::size_t idx =
                    static_cast<std::size_t>(spdMr11 & 0x07u) * 128u +
                    static_cast<std::size_t>(pchLastCmd & 0x7Fu);
                if (idx < spdNvm.size()) {
                    spdNvm[idx] = pchLastD0;
                    ++spdNvmWrites;
                }
            } else if (pchLastCmd == 0x0Bu) {
                spdMr11 = pchLastD0;
            } else if (pchLastCmd < spdMr.size()) {
                spdMr[pchLastCmd] = pchLastD0;
            }
        }
    }
};

class MockEc final : public R8EcTransport {
public:
    unsigned readCount = 0u;
    unsigned writeCount = 0u;
    std::map<std::uint16_t, std::uint8_t> ram;

    static std::uint16_t key(std::uint8_t bank, std::uint8_t off) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | off);
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        ++readCount;
        const auto it = ram.find(key(bank, offset));
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ++writeCount;
        ram[key(bank, offset)] = value;
        return 0;
    }

    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override {
        ++readCount;
        out = 0u;
        return -ENOTSUP;
    }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override {
        ++writeCount;
        return -ENOTSUP;
    }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

class MockSmbus final : public R8SmbusI2cTransport {
public:
    unsigned probeCount = 0u;
    unsigned readCount = 0u;
    unsigned writeCount = 0u;
    std::set<std::uint8_t> presentAddrs;
    std::map<std::uint16_t, std::uint8_t> regs; // (addr << 8) | cmd

    // Optional AMD SPD5118 simulation on 0xA0..0xAE
    bool simAmdSpd = false;
    std::uint8_t amdSpdMr11 = 0u;
    std::array<std::uint8_t, 64> amdSpdMr;
    std::array<std::uint8_t, 1024> amdSpdNvm;

    // Optional JESD82-511 RCD simulation on 0xB0..0xBE
    bool simRcd = false;
    std::set<std::uint8_t> rcdAddrs;
    std::map<std::uint32_t, std::array<std::uint8_t, 4>> rcdDwords; // (ch<<16)|(pg<<8)|reg
    std::uint8_t lastRcdBulkRw04ChA = 0xFFu;
    std::uint8_t lastRcdExecCmd = 0x00u;

    MockSmbus() {
        amdSpdMr.fill(0u);
        amdSpdNvm.fill(0u);
    }

    static std::uint16_t regKey(std::uint8_t addr, std::uint8_t cmd) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8u) | cmd);
    }

    static std::uint32_t rcdKey(std::uint8_t ch, std::uint8_t pg, std::uint8_t reg) {
        return (static_cast<std::uint32_t>(ch) << 16u) |
               (static_cast<std::uint32_t>(pg) << 8u) | reg;
    }

    void setReg(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val) {
        regs[regKey(addr, cmd)] = val;
    }

    std::uint8_t getReg(std::uint8_t addr, std::uint8_t cmd) const {
        const auto it = regs.find(regKey(addr, cmd));
        return (it != regs.end()) ? it->second : 0u;
    }

    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag) override {
        ++probeCount;
        if (diag) *diag = R8BusStatus();
        return (presentAddrs.count(address) != 0u) ? R8BusProbeStatus::Hit : R8BusProbeStatus::Miss;
    }

    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *diag) override {
        ++readCount;
        if (diag) *diag = R8BusStatus();
        if (simAmdSpd && address >= 0xA0u && address <= 0xAEu) {
            if ((command & 0x80u) != 0u) {
                const std::size_t off =
                    static_cast<std::size_t>(amdSpdMr11 & 0x07u) * 128u +
                    static_cast<std::size_t>(command & 0x7Fu);
                out = (off < amdSpdNvm.size()) ? amdSpdNvm[off] : 0u;
                return 0;
            }
            if (command == 0x0Bu) { out = amdSpdMr11; return 0; }
            out = (command < amdSpdMr.size()) ? amdSpdMr[command] : 0u;
            return 0;
        }
        if (simRcd && rcdAddrs.count(address) != 0u) {
            return handleRcdRead(command, out);
        }
        const auto it = regs.find(regKey(address, command));
        out = (it != regs.end()) ? it->second : 0u;
        return 0;
    }

    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *diag) override {
        ++writeCount;
        if (diag) *diag = R8BusStatus();
        if (simAmdSpd && address >= 0xA0u && address <= 0xAEu) {
            if ((command & 0x80u) != 0u) {
                const std::size_t off =
                    static_cast<std::size_t>(amdSpdMr11 & 0x07u) * 128u +
                    static_cast<std::size_t>(command & 0x7Fu);
                if (off < amdSpdNvm.size()) amdSpdNvm[off] = value;
                return 0;
            }
            if (command == 0x0Bu) { amdSpdMr11 = value; return 0; }
            if (command < amdSpdMr.size()) amdSpdMr[command] = value;
            return 0;
        }
        if (simRcd && address >= 0xB0u && address <= 0xBEu) {
            if (rcdAddrs.count(address) == 0u) return -ENXIO;
            return handleRcdWrite(command, value);
        }
        regs[regKey(address, command)] = value;
        return 0;
    }

    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override {
        out = 0u;
        return -ENOTSUP;
    }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override {
        return -ENOTSUP;
    }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                  std::uint8_t *, std::size_t, R8BusStatus *) override {
        return -ENOTSUP;
    }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                   const std::uint8_t *, std::size_t, R8BusStatus *) override {
        return -ENOTSUP;
    }
    int resetController() override { return 0; }

private:
    int rcdReadPhase_ = 0;
    int rcdWritePhase_ = 0;
    std::uint8_t rcdCh_ = 0u;
    std::uint8_t rcdPg_ = 0u;
    std::uint8_t rcdReg_ = 0u;
    std::array<std::uint8_t, 4> rcdTmp_{{0u, 0u, 0u, 0u}};
    std::array<unsigned, 2> dfePinCursor_{{0u, 0u}};

    int handleRcdWrite(std::uint8_t cmd, std::uint8_t val) {
        // Read setup (0x80 -> 0x00 ch -> 0x00 pg -> 0x40 reg)
        if (cmd == 0x80u) {
            rcdReadPhase_ = 1;
            return 0;
        }
        if (cmd == 0x00u && rcdReadPhase_ == 1) {
            rcdCh_ = val;
            rcdReadPhase_ = 2;
            return 0;
        }
        if (cmd == 0x00u && rcdReadPhase_ == 2) {
            rcdPg_ = val;
            rcdReadPhase_ = 3;
            return 0;
        }
        if (cmd == 0x40u && rcdReadPhase_ == 3) {
            rcdReg_ = val;
            rcdReadPhase_ = 4;
            return 0;
        }
        // Write sequence (0x8C -> 0x0C ch -> 0x0C pg -> 0x0C reg -> 3x 0x0C data[3..1] -> 0x4C data[0])
        if (cmd == 0x8Cu) {
            rcdWritePhase_ = 1;
            return 0;
        }
        if (cmd == 0x0Cu) {
            if (rcdWritePhase_ == 1) { rcdCh_ = val; rcdWritePhase_ = 2; }
            else if (rcdWritePhase_ == 2) { rcdPg_ = val; rcdWritePhase_ = 3; }
            else if (rcdWritePhase_ == 3) { rcdReg_ = val; rcdWritePhase_ = 4; }
            else if (rcdWritePhase_ == 4) { rcdTmp_[3] = val; rcdWritePhase_ = 5; }
            else if (rcdWritePhase_ == 5) { rcdTmp_[2] = val; rcdWritePhase_ = 6; }
            else if (rcdWritePhase_ == 6) { rcdTmp_[1] = val; rcdWritePhase_ = 7; }
            return 0;
        }
        if (cmd == 0x4Cu && rcdWritePhase_ == 7) {
            rcdTmp_[0] = val;
            rcdDwords[rcdKey(rcdCh_, rcdPg_, rcdReg_)] = rcdTmp_;
            if (rcdCh_ == 0u && rcdPg_ == 0u && rcdReg_ == 0x04u) {
                lastRcdBulkRw04ChA = val;
                lastRcdExecCmd = val;
            }
            if (rcdPg_ == 0u && rcdReg_ == 0x31u && rcdCh_ < 2u) {
                dfePinCursor_[rcdCh_] = 0u;
            }
            rcdWritePhase_ = 0;
            return 0;
        }
        return 0;
    }

    int handleRcdRead(std::uint8_t cmd, std::uint8_t &out) {
        if (cmd == 0x80u) {
            if (rcdPg_ == 2u && rcdReg_ == 0x60u && rcdCh_ < 2u) {
                const unsigned pin = dfePinCursor_[rcdCh_]++ % 8u;
                const std::uint16_t errVal =
                    static_cast<std::uint16_t>((rcdCh_ == 0u ? 10u : 200u) + pin);
                rcdTmp_[0] = static_cast<std::uint8_t>(errVal & 0xFFu);
                rcdTmp_[1] = static_cast<std::uint8_t>((errVal >> 8u) & 0xFFu);
                rcdTmp_[2] = 0u;
                rcdTmp_[3] = 0u;
            } else {
                const auto it = rcdDwords.find(rcdKey(rcdCh_, rcdPg_, rcdReg_));
                if (it != rcdDwords.end()) rcdTmp_ = it->second;
                else rcdTmp_.fill(0u);
            }
            out = 0x04u; // byte count header
            rcdReadPhase_ = 5;
            return 0;
        }
        // JESD82-511 MSB-first wire order: rcdTmp_[3], [2], [1], [0]
        if (cmd == 0x00u && rcdReadPhase_ == 5) { out = rcdTmp_[3]; rcdReadPhase_ = 6; return 0; }
        if (cmd == 0x00u && rcdReadPhase_ == 6) { out = rcdTmp_[2]; rcdReadPhase_ = 7; return 0; }
        if (cmd == 0x00u && rcdReadPhase_ == 7) { out = rcdTmp_[1]; rcdReadPhase_ = 8; return 0; }
        if (cmd == 0x40u && rcdReadPhase_ == 8) { out = rcdTmp_[0]; rcdReadPhase_ = 0; return 0; }
        out = 0u;
        return 0;
    }
};

Ddr5SpdImage makeSyntheticDdr5Spd() {
    Ddr5SpdImage img;
    auto &e = img.eeprom;
    e[0] = 0x30u;
    e[1] = 0x11u;
    e[2] = 0x12u; // DDR5
    e[3] = 0x02u; // UDIMM
    e[4] = 0x04u; // 16Gb monolithic
    e[6] = 0x20u; // x8
    e[20] = 0xA0u; e[21] = 0x01u; // tCKavgmin = 416 ps
    e[24] = 0x81u; e[25] = 0x01u;
    e[30] = 0x80u; e[31] = 0x3Eu; // tAAmin = 16000 ps
    e[192] = 0x11u;
    e[234] = 0x00u;
    e[235] = 0x22u;

    // XMP 3.0 header + Profile 1 with ';' to exercise H18 safe name decoding
    e[0x280u] = 0x0Cu;
    e[0x281u] = 0x4Au;
    e[0x282u] = 0x30u;
    e[0x283u] = 0x01u;
    const char *profName = "XMP;1";
    for (std::size_t i = 0; i < 5u; ++i) {
        e[0x28Eu + i] = static_cast<std::uint8_t>(profName[i]);
    }
    e[0x2C0u] = 0x30u;
    e[0x2C5u] = 0x4Bu; e[0x2C6u] = 0x01u; // tCK = 331 ps

    updateDdr5SpdCrcs(img, S06ExecutionPolicy::SafeHardwareWrite, false);
    return img;
}

Ddr5SpdImage makeSyntheticDdr5ExpoSpd(std::uint8_t expoRev, std::uint8_t configMask = 0x11u) {
    Ddr5SpdImage img = makeSyntheticDdr5Spd();
    auto &e = img.eeprom;
    e[832] = 'E';
    e[833] = 'X';
    e[834] = 'P';
    e[835] = 'O';
    e[836] = expoRev;
    e[837] = configMask;
    e[838] = 0x03u;
    auto writeWord = [&](std::size_t off, std::uint16_t v) {
        e[off] = static_cast<std::uint8_t>(v & 0xFFu);
        e[off + 1u] = static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
    };
    for (unsigned p = 0u; p < 2u; ++p) {
        const std::size_t base = 842u + 40u * p;
        e[base + 0u] = static_cast<std::uint8_t>(0x28u - p); // VDD: 1400 / 1350 mV
        e[base + 1u] = 0x27u;                                 // VDDQ: 1350 mV
        e[base + 2u] = 0x30u;                                 // VPP: 1800 mV
        const std::uint16_t prim[10] = {
            static_cast<std::uint16_t>(333u + 20u * p),
            static_cast<std::uint16_t>(10000u + 500u * p),
            12000u, 12000u, 28000u, 40000u, 30000u,
            295u, 160u, 130u
        };
        for (unsigned t = 0u; t < 10u; ++t) {
            writeWord(base + 4u + 2u * t, prim[t]);
        }
        const std::uint16_t enh[8] = {
            static_cast<std::uint16_t>(5000u + 100u * p),
            5000u, 20000u, 10000u, 13333u, 10000u, 2500u, 7500u
        };
        for (unsigned t = 0u; t < 8u; ++t) {
            writeWord(base + 24u + 2u * t, enh[t]);
        }
    }
    updateDdr5SpdCrcs(img, S06ExecutionPolicy::SafeHardwareWrite, false);
    return img;
}

R9PanelLiveContext makeMockContext(std::shared_ptr<MockLowLevel> ll,
                                   std::shared_ptr<MockEc> ec,
                                   std::shared_ptr<MockSmbus> mbSmb,
                                   std::shared_ptr<MockSmbus> ecSmb = std::shared_ptr<MockSmbus>()) {
    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.lowLevel = ll;
    ctx.transports.ec = ec;
    ctx.transports.mbSmb = mbSmb;
    ctx.transports.ecSmbus = ecSmb ? ecSmb : mbSmb;
    ctx.transports.clock = std::shared_ptr<R8Clock>(new VirtualClock());
    return ctx;
}

} // namespace

class R9D10GuiTest : public QObject {
    Q_OBJECT
private slots:
    void catalogAndZeroIoConstruction() {
        const R9ParityEntry *entry = findR9ParityByGuiObject("r9D10Ddr5MemPanel");
        QVERIFY(entry != nullptr);
        QCOMPARE(QString::fromStdString(entry->domain), QStringLiteral("D10"));
        QCOMPARE(QString::fromStdString(entry->cliCommand), QStringLiteral("r9-ddr5-mem"));
        QCOMPARE(static_cast<int>(entry->cliSubcommands.size()), 14);
        QCOMPARE(entry->safety, R9WriteSafety::ExplicitApplyConfirm);

        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();
        const R9PanelLiveContext ctx = makeMockContext(ll, ec, smb);

        R9D10Ddr5MemPanel panel(ctx);
        QCOMPARE(panel.objectName(), QStringLiteral("r9D10Ddr5MemPanel"));
        QCOMPARE(panel.subTabs()->count(), 8);

        // STRICT INVARIANT: ZERO hardware I/O or active timers in constructor!
        QCOMPARE(ll->totalOps, 0u);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);
        QCOMPARE(smb->probeCount, 0u);
        QCOMPARE(smb->readCount, 0u);
        QCOMPARE(smb->writeCount, 0u);

        auto *pmicTimer = panel.findChild<QTimer *>(QStringLiteral("d10PmicPollTimer"));
        auto *rcdTimer = panel.findChild<QTimer *>(QStringLiteral("d10RcdErrPollTimer"));
        QVERIFY(pmicTimer != nullptr && !pmicTimer->isActive());
        QVERIFY(rcdTimer != nullptr && !rcdTimer->isActive());

        // Cold reset gate MUST be unchecked & disabled by default!
        auto *allowCf9 = panel.findChild<QCheckBox *>(QStringLiteral("d10AllowColdResetCheck"));
        auto *reqCf9 = panel.findChild<QCheckBox *>(QStringLiteral("d10RequestColdResetCheck"));
        QVERIFY(allowCf9 != nullptr && !allowCf9->isChecked());
        QCOMPARE(allowCf9->text(), QStringLiteral("Allow Cold Reset (0xCF9)"));
        QVERIFY(reqCf9 != nullptr && !reqCf9->isChecked() && !reqCf9->isEnabled());

        // Offline empty-context construction must also succeed cleanly
        R9D10Ddr5MemPanel offlinePanel;
        QCOMPARE(offlinePanel.objectName(), QStringLiteral("r9D10Ddr5MemPanel"));
        QVERIFY(offlinePanel.statusText().contains(QStringLiteral("Offline")));
    }

    void spdReadWriteDecodeAndExport() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();

        const Ddr5SpdImage synth = makeSyntheticDdr5Spd();
        ll->simPchSpd = true;
        ll->pchBase = 0xEFA0u;
        ll->spdMr = synth.mrRegs;
        ll->spdNvm = synth.eeprom;

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));
        panel.findChild<QSpinBox *>(QStringLiteral("d10SpdTwrSpin"))->setValue(0);

        // 1. Live spd-read via Intel PCH Process-Call transport (ctx.transports.lowLevel)
        panel.findChild<QPushButton *>(QStringLiteral("d10SpdReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(panel.spdSession().isLoaded());
        QCOMPARE(panel.findChild<QProgressBar *>(QStringLiteral("d10SpdProgress"))->value(), 100);
        auto *spdTable = panel.findChild<QTableWidget *>(QStringLiteral("d10SpdTable"));
        QVERIFY(spdTable->rowCount() >= 4);

        // Verify H18 safe profile name ("XMP;1", NOT "XMPj1")
        bool foundSafeXmpName = false;
        for (int r = 0; r < spdTable->rowCount(); ++r) {
            if (spdTable->item(r, 1) && spdTable->item(r, 1)->text() == QStringLiteral("XMP;1")) {
                foundSafeXmpName = true;
            }
        }
        QVERIFY(foundSafeXmpName);

        // 2. spd-write cancel via confirmation hook -> ZERO EEPROM writes
        int confirmCalls = 0;
        panel.setConfirmHook([&](const QString &, const QString &) {
            ++confirmCalls;
            return false;
        });
        panel.findChild<QPushButton *>(QStringLiteral("d10SpdWriteBtn"))->click();
        QCOMPARE(confirmCalls, 1);
        QCOMPARE(ll->spdNvmWrites, 0u);
        QCOMPARE(panel.lastError(), -ECANCELED);

        // 3. spd-write BIOS WP locked -> fails closed (-EACCES), ZERO EEPROM writes
        ll->spdBiosWpLocked = true;
        panel.setConfirmHook([&](const QString &, const QString &) {
            ++confirmCalls;
            return true;
        });
        panel.findChild<QPushButton *>(QStringLiteral("d10SpdWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EACCES);
        QCOMPARE(ll->spdNvmWrites, 0u);

        // 4. spd-write unlocked & confirmed -> writes all 1024 bytes cleanly
        ll->spdBiosWpLocked = false;
        panel.findChild<QPushButton *>(QStringLiteral("d10SpdWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(ll->spdNvmWrites, 1024u);

        // 5. Export 0x450 .bin + offline load & hex spd-decode round-trip
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString binPath = tmpDir.filePath(QStringLiteral("test_spd.bin"));
        QVERIFY(panel.exportSpdBinToFile(binPath));
        QFile f(binPath);
        QVERIFY(f.exists());
        QCOMPARE(f.size(), static_cast<qint64>(kDdr5SpdBinFileSize));

        R9D10Ddr5MemPanel offlinePanel;
        QVERIFY(offlinePanel.loadSpdFromFile(binPath));
        QVERIFY(offlinePanel.spdSession().isLoaded());
        const QString hexPreview = offlinePanel.findChild<QPlainTextEdit *>(QStringLiteral("d10SpdHexEdit"))->toPlainText();
        QVERIFY(!hexPreview.isEmpty());
        QVERIFY(offlinePanel.decodeSpdHexText(hexPreview));
        QCOMPARE(offlinePanel.lastError(), 0);

        // 6. AMD SMBus + EC mux release path (AmdSpd5118Transport via ctx.transports.mbSmb + ec)
        smb->simAmdSpd = true;
        smb->amdSpdNvm = synth.eeprom;
        ec->ram[MockEc::key(0u, 0x40u)] = 0x01u;
        panel.findChild<QComboBox *>(QStringLiteral("d10SpdBusCombo"))->setCurrentIndex(2); // AMD SMBus
        panel.findChild<QCheckBox *>(QStringLiteral("d10SpdEcMuxCheck"))->setChecked(true);
        QVERIFY(panel.readSpdLive());
        QCOMPARE(ec->ram[MockEc::key(0u, 0x40u)], static_cast<std::uint8_t>(0x00u));
    }

    void pmicReadWriteRawAndMaxout() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();
        smb->presentAddrs.insert(0x90u);
        smb->setReg(0x90u, 0x3Cu, 0x80u); // Renesas
        smb->setReg(0x90u, 0x3Du, 0xB3u);
        smb->setReg(0x90u, 0x2Fu, 0x04u); // Programmable
        smb->setReg(0x90u, 0x2Bu, 0x42u); // V18=1800, V10=1000, 5mV step
        smb->setReg(0x90u, 0x21u, 0x78u); // SWA=1100 mV
        smb->setReg(0x90u, 0x25u, 0x78u); // SWB=1100 mV
        smb->setReg(0x90u, 0x27u, 0x78u); // SWC=1800 mV
        smb->setReg(0x90u, 0x1Au, 0xAAu);
        smb->setReg(0x90u, 0x1Bu, 0x54u);
        smb->setReg(0x90u, 0x31u, 0x49u);
        smb->setReg(0x90u, 0x0Cu, 0x10u); // 2.0 A
        smb->setReg(0x90u, 0x0Eu, 0x08u); // 1.0 A
        smb->setReg(0x90u, 0x0Fu, 0x04u); // 0.5 A
        smb->setReg(0x90u, 0x33u, 0x20u); // 85C

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));

        // 1. pmic-read + verify H06 safe R1B update + D10-BUG-2 JEDEC R1B[1] polarity:
        //    sum_current(false) SETS bit 1 (individual), then clears bit 6 -> (0x54 | 0x02) & ~0x40 = 0x16.
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.lastPmicSettings().vendor, PmicVendor::Renesas);
        QCOMPARE(panel.lastPmicSettings().swaMv, 1100u);
        QCOMPARE(QString::fromStdString(panel.lastPmicTelemetry().tempLabel), QStringLiteral("85C"));
        QCOMPARE(smb->getReg(0x90u, 0x1Bu), static_cast<std::uint8_t>(0x16u));
        QCOMPARE(setPmicSumCurrent(*smb, 0x90u, true, S06ExecutionPolicy::SafeHardwareWrite), 0);
        QCOMPARE(smb->getReg(0x90u, 0x1Bu), static_cast<std::uint8_t>(0x14u));
        QCOMPARE(setPmicSumCurrent(*smb, 0x90u, false, S06ExecutionPolicy::SafeHardwareWrite), 0);
        QCOMPARE(smb->getReg(0x90u, 0x1Bu), static_cast<std::uint8_t>(0x16u));

        // 2. pmic-write cancel vs approve
        panel.findChild<QSpinBox *>(QStringLiteral("d10PmicSwaSpin"))->setValue(1250);
        const unsigned writesBefore = smb->writeCount;
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicWriteBtn"))->click();
        QCOMPARE(smb->writeCount, writesBefore);
        QCOMPARE(panel.lastError(), -ECANCELED);

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.lastPmicSettings().swaMv, 1250u);

        // D10-R10-01 & D10-R10-07: Anpec High-V toggle gated strictly on unlocked Anpec (0x0B/0x10),
        // and unchecking toggles R2B[5:3] back OFF to 5 mV cleanly.
        auto *anpecChk = panel.findChild<QCheckBox *>(QStringLiteral("d10PmicAnpecHighVCheck"));
        QVERIFY(anpecChk != nullptr && !anpecChk->isEnabled()); // Renesas -> disabled!
        anpecChk->setChecked(true); // Forced check on Renesas MUST NOT touch R2B[5:3]!
        smb->setReg(0x90u, 0x2Bu, 0x42u);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<std::uint8_t>(smb->getReg(0x90u, 0x2Bu) & 0x38u), static_cast<std::uint8_t>(0x00u));

        // Switch fixture to Richtek (0x8A/0x8C) -> MUST decode as Richtek (NOT Anpec!) & stay disabled
        smb->setReg(0x90u, 0x3Cu, 0x8Au);
        smb->setReg(0x90u, 0x3Du, 0x8Cu);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicReadBtn"))->click();
        QCOMPARE(panel.lastPmicSettings().vendor, PmicVendor::Richtek);
        QVERIFY(!anpecChk->isEnabled());

        // Switch fixture to unlocked Anpec (0x0B/0x10) starting in 10 mV High-V mode (R2B=0x7A)
        smb->setReg(0x90u, 0x3Cu, 0x0Bu);
        smb->setReg(0x90u, 0x3Du, 0x10u);
        smb->setReg(0x90u, 0x2Bu, 0x7Au); // V18=1800, V10=1000, bits 5,4,3 set
        smb->setReg(0x90u, 0x21u, 0x64u); // 800 + 50*10 = 1300 mV
        smb->setReg(0x90u, 0x25u, 0x64u);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicReadBtn"))->click();
        QCOMPARE(panel.lastPmicSettings().vendor, PmicVendor::Anpec);
        QVERIFY(anpecChk->isEnabled() && anpecChk->isChecked());
        // Uncheck Anpec High-V and apply -> clears R2B[5:3] and switches back to 5 mV step!
        anpecChk->setChecked(false);
        panel.findChild<QSpinBox *>(QStringLiteral("d10PmicSwaSpin"))->setValue(1150);
        panel.findChild<QSpinBox *>(QStringLiteral("d10PmicSwbSpin"))->setValue(1150);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<std::uint8_t>(smb->getReg(0x90u, 0x2Bu) & 0x38u), static_cast<std::uint8_t>(0x00u));
        QCOMPARE(panel.lastPmicSettings().swaStepMv, 5u);
        QCOMPARE(panel.lastPmicSettings().swbStepMv, 5u);
        // Check Anpec High-V back ON -> sets R2B[5,3] (0x28) and switches to 10 mV step!
        anpecChk->setChecked(true);
        panel.findChild<QSpinBox *>(QStringLiteral("d10PmicSwaSpin"))->setValue(1600);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<std::uint8_t>(smb->getReg(0x90u, 0x2Bu) & 0x28u), static_cast<std::uint8_t>(0x28u));
        QCOMPARE(panel.lastPmicSettings().swaStepMv, 10u);

        // 3. Maxout All Limits blocked unless checkbox AND confirmation both approve
        const unsigned writesBeforeMaxout = smb->writeCount;
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicMaxoutBtn"))->click();
        QCOMPARE(panel.lastError(), -EPERM);
        QCOMPARE(smb->writeCount, writesBeforeMaxout);

        panel.findChild<QCheckBox *>(QStringLiteral("d10PmicMaxoutConfirmCheck"))->setChecked(true);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicMaxoutBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(smb->writeCount > writesBeforeMaxout);

        // 4. pmic-raw read (twice to confirm H12 fix!) + gated raw write
        panel.findChild<QSpinBox *>(QStringLiteral("d10PmicRawCountSpin"))->setValue(64);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicRawReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.findChild<QTableWidget *>(QStringLiteral("d10PmicRawTable"))->rowCount(), 64);

        panel.findChild<QPushButton *>(QStringLiteral("d10PmicRawReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.findChild<QTableWidget *>(QStringLiteral("d10PmicRawTable"))->rowCount(), 64);

        panel.findChild<QLineEdit *>(QStringLiteral("d10PmicRawRegEdit"))->setText(QStringLiteral("0x25"));
        panel.findChild<QLineEdit *>(QStringLiteral("d10PmicRawValEdit"))->setText(QStringLiteral("0x82"));
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicRawWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -ECANCELED);

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicRawWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(smb->getReg(0x90u, 0x25u), static_cast<std::uint8_t>(0x82u));
    }

    void ecPmic2ColdResetDoubleGate() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));
        auto *allowCf9 = panel.findChild<QCheckBox *>(QStringLiteral("d10AllowColdResetCheck"));
        auto *reqCf9 = panel.findChild<QCheckBox *>(QStringLiteral("d10RequestColdResetCheck"));
        auto *applyBtn = panel.findChild<QPushButton *>(QStringLiteral("d10EcPmic2ApplyBtn"));

        // Case A: Forced request while Allow Cold Reset is UNCHECKED -> hard blocked (-EPERM), 0 writes
        reqCf9->setChecked(true);
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        applyBtn->click();
        QCOMPARE(panel.lastError(), -EPERM);
        QCOMPARE(ec->writeCount, 0u);
        QCOMPARE(static_cast<int>(ll->cf9Writes.size()), 0);
        QVERIFY(!reqCf9->isChecked());

        // Case B: Normal EC_PMIC2 write without cold reset -> 1 confirm, RMW EC Bank 1 preserving
        // untouched bits (BUG-C1/C2/C3: 0x73[7:6], 0x74[0] with 0x38 driven by highVMode, 0x75..0x77[0], 0x7A[7:2]), 0 CF9 writes
        ec->ram[MockEc::key(1u, 0x73u)] = 0xC0u;
        ec->ram[MockEc::key(1u, 0x74u)] = 0x11u; // bit 4 cleared when highVMode=false, bit 0 preserved!
        ec->ram[MockEc::key(1u, 0x75u)] = 0x01u;
        ec->ram[MockEc::key(1u, 0x76u)] = 0x01u;
        ec->ram[MockEc::key(1u, 0x77u)] = 0x01u;
        ec->ram[MockEc::key(1u, 0x7Au)] = 0xFCu;
        int confirmStep = 0;
        panel.setConfirmHook([&](const QString &, const QString &) {
            ++confirmStep;
            return true;
        });
        applyBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<std::uint8_t>(ec->ram[MockEc::key(1u, 0x73u)] & 0xC0u), static_cast<std::uint8_t>(0xC0u));
        QCOMPARE(static_cast<std::uint8_t>(ec->ram[MockEc::key(1u, 0x74u)] & 0x39u), static_cast<std::uint8_t>(0x01u));
        QCOMPARE(static_cast<std::uint8_t>(ec->ram[MockEc::key(1u, 0x75u)] & 0x01u), static_cast<std::uint8_t>(0x01u));
        QCOMPARE(static_cast<std::uint8_t>(ec->ram[MockEc::key(1u, 0x76u)] & 0x01u), static_cast<std::uint8_t>(0x01u));
        QCOMPARE(static_cast<std::uint8_t>(ec->ram[MockEc::key(1u, 0x77u)] & 0x01u), static_cast<std::uint8_t>(0x01u));
        QCOMPARE(static_cast<std::uint8_t>(ec->ram[MockEc::key(1u, 0x7Au)] & 0xFCu), static_cast<std::uint8_t>(0xFCu));
        QCOMPARE(confirmStep, 1);
        QVERIFY(ec->writeCount > 0u);
        QCOMPARE(static_cast<int>(ll->cf9Writes.size()), 0);

        // Case C: Allow checked + Request checked, Step 1 approved, Step 2 DENIED -> 0 EC/CF9 writes!
        const unsigned ecWritesBefore = ec->writeCount;
        allowCf9->setChecked(true);
        QVERIFY(reqCf9->isEnabled());
        reqCf9->setChecked(true);
        confirmStep = 0;
        panel.setConfirmHook([&](const QString &, const QString &) {
            ++confirmStep;
            return confirmStep == 1; // approve step 1, deny step 2
        });
        applyBtn->click();
        QCOMPARE(confirmStep, 2);
        QCOMPARE(panel.lastError(), -ECANCELED);
        QCOMPARE(ec->writeCount, ecWritesBefore);
        QCOMPARE(static_cast<int>(ll->cf9Writes.size()), 0);
        QVERIFY(!reqCf9->isChecked());

        // Case D: Suppressed dialogs with NO confirmHook -> defense-in-depth blocks 0xCF9!
        reqCf9->setChecked(true);
        panel.setConfirmHook(R9ConfirmHook());
        panel.setSuppressDialogs(true);
        panel.setDefaultConfirmWhenSuppressed(true);
        applyBtn->click();
        QCOMPARE(panel.lastError(), -ECANCELED);
        QCOMPARE(static_cast<int>(ll->cf9Writes.size()), 0);
        QVERIFY(!reqCf9->isChecked());

        // Case E: Allow checked + Request checked + BOTH confirmations approved -> fires outb(0xCF9, 0x0E)
        reqCf9->setChecked(true);
        confirmStep = 0;
        panel.setConfirmHook([&](const QString &, const QString &) {
            ++confirmStep;
            return true;
        });
        applyBtn->click();
        QCOMPARE(confirmStep, 2);
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<int>(ll->cf9Writes.size()), 1);
        QCOMPARE(ll->cf9Writes[0], 0x0Eu);
        QVERIFY(!reqCf9->isChecked());

        // Case F: Unchecking Allow Cold Reset disables & unchecks Request Cold Reset
        reqCf9->setChecked(true);
        allowCf9->setChecked(false);
        QVERIFY(!reqCf9->isEnabled());
        QVERIFY(!reqCf9->isChecked());
    }

    void ckdAndRcdReadWriteAndErrors() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();

        // Seed CKD @ 0xB0
        smb->presentAddrs.insert(0xB0u);
        for (std::size_t i = 0; i < kDdr5CkdRegCount; ++i) {
            smb->setReg(0xB0u, kDdr5CkdRegOffsets[i], static_cast<std::uint8_t>(0x10u + i));
        }

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // 1. CKD discover, read, edit, gated write
        QVERIFY(panel.discoverCkdLive());
        panel.findChild<QPushButton *>(QStringLiteral("d10CkdReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.lastCkdRegs()[0], static_cast<std::uint8_t>(0x10u));
        QCOMPARE(panel.lastCkdRegs()[24], static_cast<std::uint8_t>(0x28u));

        auto *ckdTable = panel.findChild<QTableWidget *>(QStringLiteral("d10CkdTable"));
        ckdTable->item(0, 1)->setText(QStringLiteral("0x5A"));
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QPushButton *>(QStringLiteral("d10CkdWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -ECANCELED);
        QCOMPARE(smb->getReg(0xB0u, 0x00u), static_cast<std::uint8_t>(0x10u));

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QPushButton *>(QStringLiteral("d10CkdWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(smb->getReg(0xB0u, 0x00u), static_cast<std::uint8_t>(0x5Au));

        // 2. RCD discover, 576B snapshot read, RW04=0x00 bulk-write guard, DWORD & DFE errors
        smb->simRcd = true;
        smb->rcdAddrs.insert(0xB0u);
        std::array<std::uint8_t, 4> rw04Seed{{0xFFu, 0x11u, 0x22u, 0x33u}};
        smb->rcdDwords[MockSmbus::rcdKey(0u, 0u, 0x04u)] = rw04Seed;

        QVERIFY(panel.discoverRcdLive());
        panel.findChild<QPushButton *>(QStringLiteral("d10RcdReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.lastRcdSnapshot().chCommon[0][4], static_cast<std::uint8_t>(0xFFu));
        QVERIFY(panel.findChild<QPlainTextEdit *>(QStringLiteral("d10RcdDumpView"))->toPlainText()
                    .contains(QStringLiteral("RCD 0xB0")));

        // Bulk write MUST force RW04 = 0x00!
        panel.findChild<QPushButton *>(QStringLiteral("d10RcdWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(smb->lastRcdBulkRw04ChA, static_cast<std::uint8_t>(0x00u));

        // DWORD write H14 guard: reject != 4 bytes
        panel.findChild<QLineEdit *>(QStringLiteral("d10RcdDwordEdit"))->setText(QStringLiteral("AA BB"));
        panel.findChild<QPushButton *>(QStringLiteral("d10RcdDwordWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EINVAL);

        panel.findChild<QLineEdit *>(QStringLiteral("d10RcdRegEdit"))->setText(QStringLiteral("0x10"));
        panel.findChild<QLineEdit *>(QStringLiteral("d10RcdDwordEdit"))->setText(QStringLiteral("11 22 33 44"));
        panel.findChild<QPushButton *>(QStringLiteral("d10RcdDwordWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        panel.findChild<QLineEdit *>(QStringLiteral("d10RcdDwordEdit"))->setText(QStringLiteral("00 00 00 00"));
        panel.findChild<QPushButton *>(QStringLiteral("d10RcdDwordReadBtn"))->click();
        QCOMPARE(panel.findChild<QLineEdit *>(QStringLiteral("d10RcdDwordEdit"))->text(),
                 QStringLiteral("11 22 33 44"));

        // RCD explicit RW04 command (D10-BUG-1: RMW must NOT byte-swap RW05..RW07!)
        panel.findChild<QLineEdit *>(QStringLiteral("d10RcdCmdEdit"))->setText(QStringLiteral("0x07"));
        panel.findChild<QPushButton *>(QStringLiteral("d10RcdExecCmdBtn"))->click();
        QCOMPARE(smb->rcdDwords[MockSmbus::rcdKey(0u, 0u, 0x04u)][0], static_cast<std::uint8_t>(0x07u));
        QCOMPARE(smb->rcdDwords[MockSmbus::rcdKey(0u, 0u, 0x04u)][1], static_cast<std::uint8_t>(0x11u));
        QCOMPARE(smb->rcdDwords[MockSmbus::rcdKey(0u, 0u, 0x04u)][2], static_cast<std::uint8_t>(0x22u));
        QCOMPARE(smb->rcdDwords[MockSmbus::rcdKey(0u, 0u, 0x04u)][3], static_cast<std::uint8_t>(0x33u));
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(smb->lastRcdExecCmd, static_cast<std::uint8_t>(0x07u));

        // rcd-errors DFE monitor poll
        panel.findChild<QPushButton *>(QStringLiteral("d10RcdErrorsBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        auto *errTable = panel.findChild<QTableWidget *>(QStringLiteral("d10RcdErrorsTable"));
        QCOMPARE(errTable->rowCount(), 8);
        QCOMPARE(errTable->item(0, 1)->text(), QStringLiteral("10"));
        QCOMPARE(errTable->item(7, 2)->text(), QStringLiteral("207"));
    }

    void dimmFlexMemtimeDramTunersAndCaptureExport() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();

        // Seed DIMM Flex (ARL STRIX -> temp reg 0x05)
        ec->ram[MockEc::key(1u, 0xC1u)] = 1u;
        ec->ram[MockEc::key(1u, 0xC5u)] = 2u; // active level 3
        ec->ram[MockEc::key(1u, 0xC6u)] = 44u;
        ec->ram[MockEc::key(1u, 0xC7u)] = 56u;
        ec->ram[MockEc::key(1u, 0x05u)] = 49u;

        // Seed Intel MCHBAR, NVL SAGV, Freq, ODT, GNR training regs
        const std::uint64_t mchbar = 0x00000002FEDC0000ULL;
        const std::uint64_t pciKey48 = 0x48u;
        const std::uint64_t pciKey4C = 0x4Cu;
        ll->pci[0x00u] = 0x7D008086u; // Intel host bridge (vendor 0x8086)
        ll->pci[pciKey48] = static_cast<std::uint32_t>(mchbar & 0xFFFFFFFFULL) | 1u;
        ll->pci[pciKey4C] = static_cast<std::uint32_t>(mchbar >> 32u);
        ll->simSagv = true;
        ll->sagvMchbar = mchbar;
        ll->sagvPoint = 1u;
        ll->mem[mchbar + 0x13D98u] = 0x00001800u;
        ll->mem[mchbar + 0xE088u] = 0x00000101u; // NVL ODT bit 8 + GDM bit 0
        ll->msrPayload = 0u; // CR raw = 0 -> R8 display "1"

        for (std::size_t i = 0; i < 4u; ++i) {
            ll->mem[mchbar + 0x3F10u + 4u * i] = 0x100u + static_cast<std::uint32_t>(i);
            ll->mem[mchbar + 0x3F30u + 4u * i] = 0x200u + static_cast<std::uint32_t>(i);
            ll->mem[mchbar + 0x3F40u + 4u * i] = 0x300u + static_cast<std::uint32_t>(i);
        }

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // 1. DIMM Flex read, gated apply, CSV decode/encode
        panel.findChild<QComboBox *>(QStringLiteral("d10FlexGenCombo"))->setCurrentIndex(1); // ARL
        panel.findChild<QLineEdit *>(QStringLiteral("d10FlexBoardEdit"))->setText(QStringLiteral("ROG STRIX Z890"));
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.lastDimmFlexStatus().activeLevel, static_cast<std::uint8_t>(3u));
        QCOMPARE(panel.lastDimmFlexStatus().temperatureC, static_cast<std::uint8_t>(49u));

        panel.findChild<QSpinBox *>(QStringLiteral("d10FlexL1Spin"))->setValue(42);
        panel.findChild<QSpinBox *>(QStringLiteral("d10FlexL2Spin"))->setValue(58);
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexApplyBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(ec->ram[MockEc::key(1u, 0xC6u)], static_cast<std::uint8_t>(42u));
        QCOMPARE(ec->ram[MockEc::key(1u, 0xC7u)], static_cast<std::uint8_t>(58u));

        QVERIFY(panel.decodeDimmFlexCsvText(QStringLiteral("28,34,34,72,106")));
        QCOMPARE(panel.encodeDimmFlexCsvFromTable(), QStringLiteral("28,34,34,72,106"));
        // D10-R10-04: real dimm_flex mem_profile.sav trailing-comma multi-row CSV
        QVERIFY(panel.decodeDimmFlexCsvText(QStringLiteral("28,34,\n34,72,\n")));
        QCOMPARE(panel.encodeDimmFlexCsvFromTable(), QStringLiteral("28,34,34,72"));

        // 2. memtime: resolve MCHBAR, freq/ODT, SAGV read/write (H01 check!), NVL timing read/write (0x3D skip!), GNR calc & training
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeResolveBarBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.findChild<QLineEdit *>(QStringLiteral("d10MemtimeBarEdit"))->text(),
                 QStringLiteral("0x2FEDC0000"));

        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadFreqBtn"))->click();
        QCOMPARE(panel.lastError(), 0);

        panel.findChild<QPushButton *>(QStringLiteral("d10SagvReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.findChild<QSpinBox *>(QStringLiteral("d10SagvPointSpin"))->value(), 1);

        panel.findChild<QSpinBox *>(QStringLiteral("d10SagvPointSpin"))->setValue(2);
        panel.findChild<QPushButton *>(QStringLiteral("d10SagvWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(ll->sagvPoint, static_cast<std::uint8_t>(2u));
        for (std::size_t i = 0; i < ll->memWrites.size(); ++i) {
            QVERIFY(ll->memWrites[i].phys >= mchbar); // H01 safe MCHBAR composition!
        }

        // Read NVL timing index 5 (CR raw=0 -> "1")
        panel.findChild<QSpinBox *>(QStringLiteral("d10TimingUiIdxSpin"))->setValue(5);
        panel.findChild<QPushButton *>(QStringLiteral("d10TimingReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(panel.statusText().contains(QStringLiteral("display=1")));

        // Write NVL timing index 0x3D (61 = tRPPB) -> skipped safely with 0 new MSR writes!
        const unsigned msrWritesBeforeSkip = ll->msrWriteCount;
        panel.findChild<QSpinBox *>(QStringLiteral("d10TimingUiIdxSpin"))->setValue(0x3D);
        panel.findChild<QPushButton *>(QStringLiteral("d10TimingWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(ll->msrWriteCount, msrWritesBeforeSkip);

        // D10-R10-03: Write split tRDPDEN (0x21) = 0x2A5 -> reg 6 [31:27]=0x05, reg 7 [4:0]=0x15
        ll->ocmbRegs[0x0006u] = 0x05A5A5A5u;
        ll->ocmbRegs[0x0007u] = 0xFFFFFFE0u;
        panel.findChild<QSpinBox *>(QStringLiteral("d10TimingValSpin"))->setValue(0x2A5);
        panel.findChild<QPushButton *>(QStringLiteral("d10TrdpdenWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(ll->msrWriteCount > msrWritesBeforeSkip);
        QCOMPARE(ll->ocmbRegs[0x0006u], (0x05A5A5A5u & 0x07FFFFFFu) | (0x05u << 27u));
        QCOMPARE(ll->ocmbRegs[0x0007u], 0xFFFFFFE0u | 0x15u);

        // D10-R10-02: GearDown ceil(35/2)=18 & overflow rejection (-ERANGE)
        panel.findChild<QSpinBox *>(QStringLiteral("d10TimingUiIdxSpin"))->setValue(0);
        panel.findChild<QLineEdit *>(QStringLiteral("d10TimingRegEdit"))->setText(QStringLiteral("0x02"));
        panel.findChild<QLineEdit *>(QStringLiteral("d10TimingMaskEdit"))->setText(QStringLiteral("0x3F"));
        panel.findChild<QCheckBox *>(QStringLiteral("d10TimingGeardownCheck"))->setChecked(true);
        panel.findChild<QSpinBox *>(QStringLiteral("d10TimingValSpin"))->setValue(35);
        ll->ocmbRegs[0x0002u] = 0xAA00u;
        panel.findChild<QPushButton *>(QStringLiteral("d10TimingWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(ll->ocmbRegs[0x0002u], 0xAA12u); // 18 = 0x12
        panel.findChild<QCheckBox *>(QStringLiteral("d10TimingGeardownCheck"))->setChecked(false);
        panel.findChild<QSpinBox *>(QStringLiteral("d10TimingValSpin"))->setValue(64); // > 0x3F
        panel.findChild<QPushButton *>(QStringLiteral("d10TimingWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -ERANGE);
        panel.findChild<QLineEdit *>(QStringLiteral("d10TimingMaskEdit"))->setText(QStringLiteral("0xFF"));
        panel.findChild<QSpinBox *>(QStringLiteral("d10TimingValSpin"))->setValue(30);

        // Offline GNR-SP actual timing + live GNR training read
        panel.findChild<QComboBox *>(QStringLiteral("d10GnrFieldCombo"))->setCurrentText(QStringLiteral("T_RP"));
        panel.findChild<QSpinBox *>(QStringLiteral("d10GnrRawSpin"))->setValue(20);
        panel.findChild<QSpinBox *>(QStringLiteral("d10GnrCrSpin"))->setValue(2);
        panel.findChild<QPushButton *>(QStringLiteral("d10GnrCalcBtn"))->click();
        QVERIFY(panel.statusText().contains(QStringLiteral("T_RP = 42")));

        panel.findChild<QPushButton *>(QStringLiteral("d10GnrTrainReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.lastGnrTraining().rtl[0], 0x100u);
        QCOMPARE(panel.lastGnrTraining().iocomp[3], 0x303u);

        // GNR-SP memtime writes MUST fail closed with -EOPNOTSUPP & 0 bus writes (CLI parity)
        panel.findChild<QComboBox *>(QStringLiteral("d10MemtimeGenCombo"))->setCurrentIndex(2); // GNR-SP
        const unsigned opsBeforeGnrWrites = ll->totalOps;
        panel.findChild<QPushButton *>(QStringLiteral("d10SagvWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EOPNOTSUPP);
        panel.findChild<QPushButton *>(QStringLiteral("d10TimingWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EOPNOTSUPP);
        panel.findChild<QPushButton *>(QStringLiteral("d10TrdpdenWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EOPNOTSUPP);
        QCOMPARE(ll->totalOps, opsBeforeGnrWrites);
        panel.findChild<QComboBox *>(QStringLiteral("d10MemtimeGenCombo"))->setCurrentIndex(0);

        // 3. dram-tuners: H17 path normalization + traversal rejection + MRC #define parsing
        panel.findChild<QLineEdit *>(QStringLiteral("d10TunerPathEdit"))->setText(QStringLiteral("mrcreg\\adl\\reg1.txt"));
        panel.findChild<QPushButton *>(QStringLiteral("d10TunerNormalizeBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("d10TunerPathResult"))->text(),
                 QStringLiteral("mrcreg/adl/reg1.txt"));

        panel.findChild<QLineEdit *>(QStringLiteral("d10TunerPathEdit"))->setText(QStringLiteral("..\\secret.txt"));
        panel.findChild<QPushButton *>(QStringLiteral("d10TunerNormalizeBtn"))->click();
        QCOMPARE(panel.lastError(), -EINVAL);

        panel.findChild<QPushButton *>(QStringLiteral("d10TunerParseBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<int>(panel.lastMrcDefines().size()), 3);

        // 4. Offline capture JSON decode + JSON/CSV table export
        QVERIFY(panel.decodeOfflineCaptureJson(
            QStringLiteral("{\"schema\":1,\"board\":\"global\",\"action\":\"s06-pmic-telemetry\","
                           "\"inputs\":{\"policy\":\"safe\",\"r1a\":170,\"r1b\":84,\"ren_hack\":true}}")));
        QCOMPARE(panel.lastCaptureResult().fields.size(), static_cast<std::size_t>(5u));
        QVERIFY(!panel.decodeOfflineCaptureJson(QStringLiteral("{bad json")));
        QCOMPARE(panel.lastError(), -EINVAL);

        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        panel.subTabs()->setCurrentIndex(7);
        const QString jsonOut = tmpDir.filePath(QStringLiteral("d10_capture.json"));
        const QString csvOut = tmpDir.filePath(QStringLiteral("d10_capture.csv"));
        QVERIFY(panel.exportActiveTableJson(jsonOut));
        QVERIFY(panel.exportActiveTableCsv(csvOut));
        QVERIFY(QFile::exists(jsonOut));
        QVERIFY(QFile::exists(csvOut));

        // W-03 regression: all 4 D10 QFileDialog sites MUST honor runtime OCTOOL_SUPPRESS_DIALOGS
        // even when suppressDialogs_ was explicitly set to false!
        const bool hadEnv = qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
        const QByteArray prevEnv = qgetenv("OCTOOL_SUPPRESS_DIALOGS");
        qputenv("OCTOOL_SUPPRESS_DIALOGS", "1");
        panel.setSuppressDialogs(false);
        panel.findChild<QPushButton *>(QStringLiteral("d10SpdLoadFileBtn"))->click();
        panel.findChild<QPushButton *>(QStringLiteral("d10SpdExportBtn"))->click();
        panel.findChild<QPushButton *>(QStringLiteral("d10TunerLoadFileBtn"))->click();
        panel.findChild<QPushButton *>(QStringLiteral("d10LoadCaptureBtn"))->click();
        panel.setSuppressDialogs(true);
        if (hadEnv) qputenv("OCTOOL_SUPPRESS_DIALOGS", prevEnv);
        else qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
    }

    void amdUmcMemtimeAndIntelMchbarRefusal() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();

        // Live 9950X3D2 PCI 0:0.0 (1022:14d8) + garbage AMD 0x48/0x4C that previously triggered ioremap WARN
        ll->pci[0x00u] = 0x14D81022u;
        ll->pci[0x48u] = 0x00000080u;
        ll->pci[0x4Cu] = 0x00800000u;
        for (unsigned bank = 0u; bank < 2u; ++bank) {
            const std::uint32_t base = 0x50000u + bank * 0x100000u;
            ll->smnRegs[base + 0x200u] = 0x00050c80u;
            ll->smnRegs[base + 0x204u] = 0x26263a20u;
            ll->smnRegs[base + 0x208u] = 0x0026009cu;
            ll->smnRegs[base + 0x20Cu] = 0x18001008u;
            ll->smnRegs[base + 0x210u] = 0x00000020u;
            ll->smnRegs[base + 0x214u] = 0x0020081eu;
            ll->smnRegs[base + 0x218u] = 0x00000060u;
            ll->smnRegs[base + 0x230u] = 0x00c0ffffu;
            ll->smnRegs[base + 0x260u] = 0x00c00138u;
            ll->smnRegs[base + 0x264u] = 0x00c00138u;
            ll->smnRegs[base + 0x268u] = 0x020003b0u; // slot 2: tRFC=944, tRFC2=512
            ll->smnRegs[base + 0x2C8u] = 0x000001a0u; // tRFCsb=416
        }

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));
        // Zero constructor I/O invariant
        QCOMPARE(ll->totalOps, 0u);

        // 1. Default Auto (index 0) on AMD host routes to AMD UMC with ZERO MMIO/PCI-0x48 reads!
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadFreqBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(panel.statusText().contains(QStringLiteral("6400 MT/s")));
        QVERIFY(panel.statusText().contains(QStringLiteral("CL32-38-38-58")));
        QCOMPARE(ll->memReadCount, 0u);
        QCOMPARE(static_cast<int>(ll->memWrites.size()), 0);
        QCOMPARE(ll->pci48ReadCount, 0u);
        QCOMPARE(ll->smnE4Writes, 0u);

        // Dedicated "Read AMD UMC Timings" button also works
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadAmdUmcBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(panel.findChild<QTableWidget *>(QStringLiteral("d10MemtimeTable"))->rowCount() >= 12);

        // 2. P0 Intel MCHBAR / SAGV / OCMB / GNR reads MUST refuse cleanly on AMD host with ZERO MMIO/0x48!
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeResolveBarBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        panel.findChild<QPushButton *>(QStringLiteral("d10SagvReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        panel.findChild<QPushButton *>(QStringLiteral("d10TimingReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        panel.findChild<QPushButton *>(QStringLiteral("d10GnrTrainReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);

        // Explicit NVL (index 3) and ARL (index 1) refused on AMD host too!
        auto *genCombo = panel.findChild<QComboBox *>(QStringLiteral("d10MemtimeGenCombo"));
        genCombo->setCurrentIndex(3); // NVL
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadFreqBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        genCombo->setCurrentIndex(1); // ARL
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadFreqBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        QCOMPARE(ll->memReadCount, 0u);
        QCOMPARE(static_cast<int>(ll->memWrites.size()), 0);
        QCOMPARE(ll->pci48ReadCount, 0u);

        // Explicit AMD UMC (index 4) write ops fail closed with -EOPNOTSUPP and zero bus ops
        genCombo->setCurrentIndex(4);
        const unsigned opsBeforeAmdWrite = ll->totalOps;
        panel.findChild<QPushButton *>(QStringLiteral("d10SagvWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EOPNOTSUPP);
        panel.findChild<QPushButton *>(QStringLiteral("d10TimingWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EOPNOTSUPP);
        panel.findChild<QPushButton *>(QStringLiteral("d10TrdpdenWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EOPNOTSUPP);
        QCOMPARE(ll->totalOps, opsBeforeAmdWrite);
    }

    void autoAddrAndDiscoverParity() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();

        const Ddr5SpdImage synth = makeSyntheticDdr5Spd();
        smb->simAmdSpd = true;
        smb->amdSpdMr = synth.mrRegs;
        smb->amdSpdNvm = synth.eeprom;
        // Populate ONLY A2/B2 (0xA2/0xA6 SPD, 0x92/0x96 PMIC)
        smb->presentAddrs.insert(0xA2u);
        smb->presentAddrs.insert(0xA6u);
        smb->presentAddrs.insert(0x92u);
        smb->presentAddrs.insert(0x96u);
        smb->setReg(0x92u, 0x3Cu, 0x8Au); // Richtek
        smb->setReg(0x92u, 0x3Du, 0x8Cu);
        smb->setReg(0x92u, 0x2Fu, 0x04u);
        smb->setReg(0x92u, 0x2Bu, 0x42u);
        smb->setReg(0x92u, 0x21u, 0x78u);
        smb->setReg(0x92u, 0x25u, 0x78u);
        smb->setReg(0x92u, 0x27u, 0x78u);
        smb->setReg(0x92u, 0x33u, 0x00u);

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));
        QCOMPARE(smb->probeCount, 0u); // Zero constructor I/O

        // 1. SPD Discover + Auto read + Auto write refusal
        panel.findChild<QComboBox *>(QStringLiteral("d10SpdBusCombo"))->setCurrentIndex(2); // AMD SMBus
        panel.findChild<QPushButton *>(QStringLiteral("d10SpdDiscoverBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        auto *spdCombo = panel.findChild<QComboBox *>(QStringLiteral("d10SpdAddrCombo"));
        QCOMPARE(spdCombo->currentText(), QStringLiteral("0xA2"));
        QVERIFY(panel.statusText().contains(QStringLiteral("0xA2, 0xA6")));

        // Select Auto (last entry) and read -> auto-discovers 0xA2 and reads cleanly
        spdCombo->setCurrentIndex(spdCombo->count() - 1);
        panel.findChild<QPushButton *>(QStringLiteral("d10SpdReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(panel.statusText().contains(QStringLiteral("0xA2")));
        // Write with Auto selected fails closed (-EINVAL)
        panel.findChild<QPushButton *>(QStringLiteral("d10SpdWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EINVAL);

        // 2. PMIC Discover + Auto read + Auto write refusal
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicDiscoverBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        auto *pmicCombo = panel.findChild<QComboBox *>(QStringLiteral("d10PmicAddrCombo"));
        QCOMPARE(pmicCombo->currentText(), QStringLiteral("0x92"));
        QVERIFY(panel.statusText().contains(QStringLiteral("0x92, 0x96")));

        pmicCombo->setCurrentIndex(pmicCombo->count() - 1);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.lastPmicSettings().vendor, PmicVendor::Richtek);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EINVAL);

        // 3. PMIC Raw Discover + Auto read + Auto write refusal
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicRawDiscoverBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        auto *rawCombo = panel.findChild<QComboBox *>(QStringLiteral("d10PmicRawAddrCombo"));
        QCOMPARE(rawCombo->currentText(), QStringLiteral("0x92"));

        rawCombo->setCurrentIndex(rawCombo->count() - 1);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicRawReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(panel.statusText().contains(QStringLiteral("0x92")));
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicRawWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EINVAL);

        // 4. Empty bus with Auto fails cleanly with -ENXIO
        smb->presentAddrs.clear();
        panel.findChild<QPushButton *>(QStringLiteral("d10SpdReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENXIO);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENXIO);
        panel.findChild<QPushButton *>(QStringLiteral("d10PmicRawReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENXIO);
    }

    void expo11PerProfileBreakdown() {
        auto findRowVal = [](QTableWidget *tbl, const QString &field, QString *detailsOut = nullptr) -> QString {
            for (int r = 0; r < tbl->rowCount(); ++r) {
                if (tbl->item(r, 0) && tbl->item(r, 0)->text() == field) {
                    if (detailsOut && tbl->item(r, 2)) *detailsOut = tbl->item(r, 2)->text();
                    return tbl->item(r, 1) ? tbl->item(r, 1)->text() : QString();
                }
            }
            return QString();
        };

        // 1. Offline EXPO 1.1 (0x11) with both profiles enabled
        R9D10Ddr5MemPanel panel;
        const Ddr5SpdImage img11 = makeSyntheticDdr5ExpoSpd(0x11u, 0x11u);
        std::vector<std::uint8_t> raw11;
        QCOMPARE(encodeDdr5SpdBin(img11, raw11), 0);
        QVERIFY(panel.loadSpdBinBytes(raw11));
        QCOMPARE(panel.lastError(), 0);

        auto *spdTable = panel.findChild<QTableWidget *>(QStringLiteral("d10SpdTable"));
        QVERIFY(spdTable != nullptr);
        QString details;
        QCOMPARE(findRowVal(spdTable, QStringLiteral("AMD EXPO"), &details),
                 QStringLiteral("Rev 0x11 (1.1) (2 profiles)"));
        QCOMPARE(details, QStringLiteral("Bundle CRC VALID"));
        QVERIFY(!findRowVal(spdTable, QStringLiteral("EXPO CRC stored / computed")).isEmpty());
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO Configuration / feature bytes")),
                 QStringLiteral("11 / 03"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 1 Stored profile")), QStringLiteral("Enabled"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 1 VDD")), QStringLiteral("1400 mV"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 1 VDDQ")), QStringLiteral("1350 mV"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 1 VPP")), QStringLiteral("1800 mV"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 1 tCK minimum")), QStringLiteral("333 ps"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 1 tRFC1 minimum")), QStringLiteral("295 ns"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 1 Stored enhanced tRRD_L minimum"), &details),
                 QStringLiteral("5000 ps"));
        QCOMPARE(details, QStringLiteral("CRC OK; enable unknown"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 2 Stored profile")), QStringLiteral("Enabled"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 2 VDD")), QStringLiteral("1350 mV"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 2 tCK minimum")), QStringLiteral("353 ps"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 2 Stored enhanced tRRD_L minimum")),
                 QStringLiteral("5100 ps"));

        // 2. Offline EXPO 1.0 (0x10) with Profile 1 enabled, Profile 2 disabled
        const Ddr5SpdImage img10 = makeSyntheticDdr5ExpoSpd(0x10u, 0x01u);
        std::vector<std::uint8_t> raw10;
        QCOMPARE(encodeDdr5SpdBin(img10, raw10), 0);
        QVERIFY(panel.loadSpdBinBytes(raw10));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("AMD EXPO")),
                 QStringLiteral("Rev 0x10 (1.0) (2 profiles)"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 1 Stored profile")), QStringLiteral("Enabled"));
        QCOMPARE(findRowVal(spdTable, QStringLiteral("EXPO 2 Stored profile")), QStringLiteral("Disabled"));
        QVERIFY(findRowVal(spdTable, QStringLiteral("EXPO 2 VDD")).isEmpty());
    }

    void pmicAutoMultiDimmRead() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();

        // Populate 2 DIMMs ONLY at 0x92 (Richtek, 1100 mV, <85C) & 0x96 (Renesas, 1150 mV, 85C)
        smb->presentAddrs.insert(0x92u);
        smb->presentAddrs.insert(0x96u);

        smb->setReg(0x92u, 0x3Cu, 0x8Au); // Richtek
        smb->setReg(0x92u, 0x3Du, 0x8Cu);
        smb->setReg(0x92u, 0x2Fu, 0x04u);
        smb->setReg(0x92u, 0x2Bu, 0x42u);
        smb->setReg(0x92u, 0x21u, 0x78u); // 1100 mV
        smb->setReg(0x92u, 0x25u, 0x78u); // 1100 mV
        smb->setReg(0x92u, 0x27u, 0x78u); // 1800 mV
        smb->setReg(0x92u, 0x33u, 0x00u); // <85C

        smb->setReg(0x96u, 0x3Cu, 0x80u); // Renesas
        smb->setReg(0x96u, 0x3Du, 0xB3u);
        smb->setReg(0x96u, 0x2Fu, 0x04u);
        smb->setReg(0x96u, 0x2Bu, 0x42u);
        smb->setReg(0x96u, 0x21u, 0x8Cu); // 1150 mV
        smb->setReg(0x96u, 0x25u, 0xA0u); // 1200 mV
        smb->setReg(0x96u, 0x27u, 0x78u); // 1800 mV
        smb->setReg(0x96u, 0x33u, 0x20u); // 85C

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));
        auto *pmicCombo = panel.findChild<QComboBox *>(QStringLiteral("d10PmicAddrCombo"));
        pmicCombo->setCurrentIndex(pmicCombo->count() - 1); // Auto (0x90..0x9E)

        panel.findChild<QPushButton *>(QStringLiteral("d10PmicReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<int>(panel.lastPmicReadings().size()), 2);
        QCOMPARE(panel.lastPmicReadings()[0].addr, static_cast<std::uint8_t>(0x92u));
        QCOMPARE(panel.lastPmicReadings()[0].settings.vendor, PmicVendor::Richtek);
        QCOMPARE(panel.lastPmicReadings()[0].settings.swaMv, 1100u);
        QCOMPARE(panel.lastPmicReadings()[1].addr, static_cast<std::uint8_t>(0x96u));
        QCOMPARE(panel.lastPmicReadings()[1].settings.vendor, PmicVendor::Renesas);
        QCOMPARE(panel.lastPmicReadings()[1].settings.swaMv, 1150u);
        QCOMPARE(panel.lastPmicReadings()[1].settings.swbMv, 1200u);
        QCOMPARE(QString::fromStdString(panel.lastPmicReadings()[1].telemetry.tempLabel),
                 QStringLiteral("85C"));

        auto *pmicTable = panel.findChild<QTableWidget *>(QStringLiteral("d10PmicTable"));
        QVERIFY(pmicTable->rowCount() >= 19); // 1 summary + 2 * 9 per-DIMM rows
        auto findCell = [&](const QString &k) -> QString {
            for (int r = 0; r < pmicTable->rowCount(); ++r) {
                if (pmicTable->item(r, 0) && pmicTable->item(r, 0)->text() == k) {
                    return pmicTable->item(r, 1) ? pmicTable->item(r, 1)->text() : QString();
                }
            }
            return QString();
        };
        QCOMPARE(findCell(QStringLiteral("Detected PMIC Addrs")), QStringLiteral("0x92, 0x96"));
        QCOMPARE(findCell(QStringLiteral("[0x92] Vendor")), QStringLiteral("Richtek"));
        QVERIFY(findCell(QStringLiteral("[0x92] SWA Setpoint / ADC")).startsWith(QStringLiteral("1100 mV")));
        QCOMPARE(findCell(QStringLiteral("[0x96] Vendor")), QStringLiteral("Renesas"));
        QVERIFY(findCell(QStringLiteral("[0x96] SWA Setpoint / ADC")).startsWith(QStringLiteral("1150 mV")));
        QVERIFY(findCell(QStringLiteral("[0x96] SWB Setpoint / ADC")).startsWith(QStringLiteral("1200 mV")));
        QCOMPARE(findCell(QStringLiteral("[0x96] PMIC Temperature")), QStringLiteral("85C"));
        QVERIFY(panel.statusText().contains(QStringLiteral("0x92")));
        QVERIFY(panel.statusText().contains(QStringLiteral("0x96")));
    }

    void memtimeUmcBankAndRefreshSlotSelectors() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();

        ll->pci[0x00u] = 0x14D81022u; // AMD AM5 root complex
        // Bank 0: tCL=32, refresh slot 2 -> tRFC=944
        {
            const std::uint32_t b0 = 0x50000u;
            ll->smnRegs[b0 + 0x200u] = 0x00050c80u;
            ll->smnRegs[b0 + 0x204u] = 0x26263a20u; // tCL=32
            ll->smnRegs[b0 + 0x208u] = 0x0026009cu;
            ll->smnRegs[b0 + 0x20Cu] = 0x18001008u;
            ll->smnRegs[b0 + 0x210u] = 0x00000020u;
            ll->smnRegs[b0 + 0x214u] = 0x0020081eu;
            ll->smnRegs[b0 + 0x218u] = 0x00000060u;
            ll->smnRegs[b0 + 0x230u] = 0x00c0ffffu;
            ll->smnRegs[b0 + 0x260u] = 0x00c00138u;
            ll->smnRegs[b0 + 0x264u] = 0x00c00138u;
            ll->smnRegs[b0 + 0x268u] = 0x020003b0u; // slot 2: tRFC=944
            ll->smnRegs[b0 + 0x2C8u] = 0x000001a0u;
        }
        // Bank 1: tCL=34, refresh slot 3 -> tRFC=880 (0x370), tRFC2=480 (0x1e0), tRFCsb=384 (0x180)
        {
            const std::uint32_t b1 = 0x150000u;
            ll->smnRegs[b1 + 0x200u] = 0x00050c80u;
            ll->smnRegs[b1 + 0x204u] = 0x26263a22u; // tCL=34
            ll->smnRegs[b1 + 0x208u] = 0x0026009cu;
            ll->smnRegs[b1 + 0x20Cu] = 0x18001008u;
            ll->smnRegs[b1 + 0x210u] = 0x00000020u;
            ll->smnRegs[b1 + 0x214u] = 0x0020081eu;
            ll->smnRegs[b1 + 0x218u] = 0x00000060u;
            ll->smnRegs[b1 + 0x230u] = 0x00c0ffffu;
            ll->smnRegs[b1 + 0x260u] = 0x00c00138u;
            ll->smnRegs[b1 + 0x264u] = 0x00c00138u;
            ll->smnRegs[b1 + 0x268u] = 0x00c00138u; // slot 2 unpopulated
            ll->smnRegs[b1 + 0x26Cu] = 0x01e00370u; // slot 3: tRFC=880, tRFC2=480
            ll->smnRegs[b1 + 0x2CCu] = 0x00000180u; // slot 3: tRFCsb=384
        }

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));
        auto *bankCombo = panel.findChild<QComboBox *>(QStringLiteral("d10UmcBankCombo"));
        auto *slotCombo = panel.findChild<QComboBox *>(QStringLiteral("d10UmcRefreshSlotCombo"));
        QVERIFY(bankCombo != nullptr && bankCombo->count() == 24); // Auto + 0..22
        QVERIFY(slotCombo != nullptr && slotCombo->count() == 17); // Auto + 0..15
        QCOMPARE(bankCombo->currentData().toInt(), -1);
        QCOMPARE(slotCombo->currentData().toInt(), -1);

        // Select explicit Bank 1 + Refresh Slot 3 -> reads ONLY Bank 1 (tCL=34, tRFC=880)
        bankCombo->setCurrentIndex(2); // Bank 1
        slotCombo->setCurrentIndex(4); // Slot 3
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadAmdUmcBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(panel.statusText().contains(QStringLiteral("bank 1, slot 3")));
        QVERIFY(panel.statusText().contains(QStringLiteral("CL34-38-38-58")));

        auto *mtTable = panel.findChild<QTableWidget *>(QStringLiteral("d10MemtimeTable"));
        auto findVal = [&](const QString &k) -> QString {
            for (int r = 0; r < mtTable->rowCount(); ++r) {
                if (mtTable->item(r, 0) && mtTable->item(r, 0)->text() == k) {
                    return mtTable->item(r, 1) ? mtTable->item(r, 1)->text() : QString();
                }
            }
            return QString();
        };
        QCOMPARE(findVal(QStringLiteral("Active UMC Banks")), QStringLiteral("1"));
        QCOMPARE(findVal(QStringLiteral("tRFC / tRFC2 / tRFCsb")), QStringLiteral("880 / 480 / 384"));

        // Read Timings / Freq & ODT (Auto platform on AMD) also honors explicit Bank 1 / Slot 3
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadFreqBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(findVal(QStringLiteral("Active UMC Banks")), QStringLiteral("1"));
        QCOMPARE(findVal(QStringLiteral("tRFC / tRFC2 / tRFCsb")), QStringLiteral("880 / 480 / 384"));

        // Explicit unpopulated Bank 5 -> -ENODATA
        bankCombo->setCurrentIndex(6); // Bank 5
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadAmdUmcBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODATA);
    }

    void dimmFlexIntelOnlyGuardOnAmd() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();
        ll->amdCpuid = true; // AuthenticAMD

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));
        // STRICT INVARIANT: ZERO ctor I/O even on AMD!
        QCOMPARE(ll->totalOps, 0u);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // 1. Live DIMM Flex read refused with -ENODEV and ZERO EC reads/writes
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(panel.statusText().contains(QStringLiteral("AuthenticAMD")));
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // 2. Live DIMM Flex write cancelled dialog -> -ECANCELED before CPUID/EC check (0 extra ops)
        const unsigned opsBeforeCancel = ll->totalOps;
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexApplyBtn"))->click();
        QCOMPARE(panel.lastError(), -ECANCELED);
        QCOMPARE(ll->totalOps, opsBeforeCancel);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // 3. Live DIMM Flex write approved dialog -> -ENODEV and ZERO EC reads/writes
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexApplyBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(panel.statusText().contains(QStringLiteral("AuthenticAMD")));
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // 4. Offline CSV codec remains usable on AMD with 0 EC ops
        QVERIFY(panel.decodeDimmFlexCsvText(QStringLiteral("30,36,36,76")));
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);
    }

    void rcdZeroWriteAndEcSmbusRefusal() {
        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto mbSmb = std::make_shared<MockSmbus>();
        auto ecSmb = std::make_shared<MockSmbus>();

        mbSmb->simRcd = true;
        mbSmb->presentAddrs.insert(0xB0u);
        mbSmb->rcdAddrs.insert(0xB0u);
        // Simulate live W790 CPU VRMs at 0xBC/0xBE on EC SMBus Port 1
        ecSmb->presentAddrs.insert(0xBCu);
        ecSmb->presentAddrs.insert(0xBEu);

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, mbSmb, ecSmb));
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // 1. P0 Zero-Write RCD discovery on MB_SMB emits ZERO SMBus writes
        mbSmb->writeCount = 0u;
        QVERIFY(panel.discoverRcdLive());
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(mbSmb->writeCount, 0u);

        // 2. Selecting EC_SMBUS (index 2) MUST refuse ALL 7 RCD operations with -ENODEV & 0 EC-SMBus ops
        auto *trCombo = panel.findChild<QComboBox *>(QStringLiteral("d10TransportCombo"));
        trCombo->setCurrentIndex(2); // EC_SMBUS
        ecSmb->probeCount = 0u;
        ecSmb->readCount = 0u;
        ecSmb->writeCount = 0u;

        QVERIFY(!panel.discoverRcdLive());
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(panel.statusText().contains(QStringLiteral("0xBC/0xBE are motherboard VRMs")));

        QVERIFY(!panel.readRcdLive());
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(!panel.writeRcdLive());
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(!panel.readRcdDwordLive());
        QCOMPARE(panel.lastError(), -ENODEV);
        panel.findChild<QLineEdit *>(QStringLiteral("d10RcdDwordEdit"))->setText(QStringLiteral("11 22 33 44"));
        QVERIFY(!panel.writeRcdDwordLive());
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(!panel.executeRcdCommandLive());
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(!panel.pollRcdErrorsLive());
        QCOMPARE(panel.lastError(), -ENODEV);

        QCOMPARE(ecSmb->probeCount, 0u);
        QCOMPARE(ecSmb->readCount, 0u);
        QCOMPARE(ecSmb->writeCount, 0u);
    }

    void sprWsImcTopologyAndDimmFlexGuard() {
        auto pciKey = [](unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) -> std::uint64_t {
            return (static_cast<std::uint64_t>(bus) << 24u) |
                   (static_cast<std::uint64_t>(dev) << 19u) |
                   (static_cast<std::uint64_t>(fn) << 16u) | off;
        };

        auto ll = std::make_shared<MockLowLevel>();
        auto ec = std::make_shared<MockEc>();
        auto smb = std::make_shared<MockSmbus>();

        // Live SPR-WS (06_8F) + W790 PCI 00:00.0 (8086:09a2) + fe:00.1 (8086:3251) + bogus 147C sentinel
        ll->intelCpuid = true;
        ll->cpuidLeaf1Eax = 0x000806F8u; // Family 6, Model 0x8F (SPR)
        ll->pci[pciKey(0u, 0u, 0u, 0x00u)] = 0x09A28086u;
        ll->pci[pciKey(0xFEu, 0u, 1u, 0x00u)] = 0x32518086u;
        ll->pci[pciKey(0xFEu, 0u, 1u, 0xD0u)] = 0x000001BFu;
        ll->pci[pciKey(0xFEu, 0u, 1u, 0xD8u)] = 0x805FE280u;
        ll->pci[pciKey(0xFEu, 0u, 1u, 0xDCu)] = 0x806FE300u;
        ll->pci[pciKey(0xFEu, 0u, 1u, 0xE0u)] = 0x807FE380u;
        ll->pci[pciKey(0xFEu, 0u, 1u, 0xE4u)] = 0x808FE400u;
        ll->mem[0xDFA80000ULL + 0x2080Cu] = 0x00028091u; // MC0 1R
        ll->mem[0xDFA80000ULL + 0x20EF8u] = 0x00300F0Du; // ECC enabled
        ll->mem[0xDFB00000ULL + 0x20EF8u] = 0xFFFFFFFFu; // MC1 clock-gated
        ll->mem[0xDFB80000ULL + 0x2080Cu] = 0x00009190u; // MC2 2R
        ll->mem[0xDFB80000ULL + 0x20EF8u] = 0x00300F0Du;
        ll->mem[0xDFC00000ULL + 0x20EF8u] = 0xFFFFFFFFu; // MC3 clock-gated
        ec->ram[MockEc::key(1u, 0x0Du)] = 0x93u;         // W790 unpopulated sentinel = 147 C

        R9D10Ddr5MemPanel panel(makeMockContext(ll, ec, smb));
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // 1. memtime Auto (index 0) routes to SPR IMC Topology with ZERO PCI 0x48 reads & ZERO memWrites
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadFreqBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<int>(panel.lastSprImcTopology().populatedDimms.size()), 2);
        QCOMPARE(panel.lastSprImcTopology().populatedDimms[0].ranks, static_cast<std::uint8_t>(1u));
        QCOMPARE(panel.lastSprImcTopology().populatedDimms[1].ranks, static_cast<std::uint8_t>(2u));
        QVERIFY(panel.lastSprImcTopology().eccEnabled);
        QVERIFY(panel.statusText().contains(QStringLiteral("timings unsupported")));
        QCOMPARE(ll->pci48ReadCount, 0u);
        QCOMPARE(static_cast<int>(ll->memWrites.size()), 0);

        // Explicit SPR (index 5) read succeeds; writes return -EOPNOTSUPP with 0 bus ops
        auto *genCombo = panel.findChild<QComboBox *>(QStringLiteral("d10MemtimeGenCombo"));
        genCombo->setCurrentIndex(5);
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadFreqBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        const unsigned opsBeforeSprWrite = ll->totalOps;
        panel.findChild<QPushButton *>(QStringLiteral("d10SagvWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EOPNOTSUPP);
        panel.findChild<QPushButton *>(QStringLiteral("d10TimingWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EOPNOTSUPP);
        panel.findChild<QPushButton *>(QStringLiteral("d10TrdpdenWriteBtn"))->click();
        QCOMPARE(panel.lastError(), -EOPNOTSUPP);
        QCOMPARE(ll->totalOps, opsBeforeSprWrite);

        // Explicit NVL/ARL/GNR & MCHBAR/SAGV/Timing ops refused on SPR-WS with -ENODEV & 0 PCI 0x48 / MMIO ops
        const unsigned memReadsBeforeRefusal = ll->memReadCount;
        genCombo->setCurrentIndex(3); // NVL
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadFreqBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        genCombo->setCurrentIndex(1); // ARL
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadFreqBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        genCombo->setCurrentIndex(2); // GNR-SP
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeReadFreqBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        genCombo->setCurrentIndex(0); // Auto
        panel.findChild<QPushButton *>(QStringLiteral("d10MemtimeResolveBarBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        panel.findChild<QPushButton *>(QStringLiteral("d10SagvReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        panel.findChild<QPushButton *>(QStringLiteral("d10TimingReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        panel.findChild<QPushButton *>(QStringLiteral("d10GnrTrainReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        QCOMPARE(ll->pci48ReadCount, 0u);
        QCOMPARE(ll->memReadCount, memReadsBeforeRefusal);

        // 2. DIMM Flex read & apply refused on SPR-WS with -ENODEV and ZERO EC ops (no bogus 147 C!)
        ec->readCount = 0u;
        ec->writeCount = 0u;
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexApplyBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // Defense-in-depth Layer A: CPUID leaf 1 SPR (06_8F) guard blocks DIMM Flex even with non-0x09A0..0x09B0 PCI ID!
        ll->pci[pciKey(0u, 0u, 0u, 0x00u)] = 0x4C438086u;
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexApplyBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // Defense-in-depth Layer B: even with cpuid leaf 1 == 0, PCI 00:00.0 0x09A28086 blocks DIMM Flex!
        ll->pci[pciKey(0u, 0u, 0u, 0x00u)] = 0x09A28086u;
        ll->cpuidLeaf1Eax = 0u;
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexReadBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        panel.findChild<QPushButton *>(QStringLiteral("d10FlexApplyBtn"))->click();
        QCOMPARE(panel.lastError(), -ENODEV);
        QCOMPARE(ec->readCount, 0u);
        QCOMPARE(ec->writeCount, 0u);

        // Offline CSV stays usable on SPR-WS
        QVERIFY(panel.decodeDimmFlexCsvText(QStringLiteral("30,36,36,76")));
        QCOMPARE(panel.lastError(), 0);
    }

    void w790EnsureMbSmbAndSprI3cDiagnostic() {
        auto pciKey = [](unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) -> std::uint64_t {
            return (static_cast<std::uint64_t>(bus) << 24u) |
                   (static_cast<std::uint64_t>(dev) << 19u) |
                   (static_cast<std::uint64_t>(fn) << 16u) | off;
        };

        // 1. Real live bundle with PCI 00:1f.4 8086:7aa3 class 0x0c05 BAR4 0x0781:
        //    untouched default "0xEFA0" in d10SpdBaseEdit auto-discovers 0x0780 with 0 touches to 0xEFA0!
        auto ll = std::make_shared<MockLowLevel>();
        const Ddr5SpdImage synth = makeSyntheticDdr5Spd();
        ll->simPchSpd = true;
        ll->pchBase = 0x0780u;
        ll->spdMr = synth.mrRegs;
        ll->spdNvm = synth.eeprom;
        ll->pci[pciKey(0u, 0x1Fu, 4u, 0x00u)] = 0x7AA38086u;
        ll->pci[pciKey(0u, 0x1Fu, 4u, 0x04u)] = 0x00000003u;
        ll->pci[pciKey(0u, 0x1Fu, 4u, 0x08u)] = 0x0C050011u;
        ll->pci[pciKey(0u, 0x1Fu, 4u, 0x20u)] = 0x00000781u;

        R9PanelLiveContext liveCtx;
        liveCtx.suppressDialogs = true;
        liveCtx.transports = makeR9LiveTransportBundleFromBus(ll);
        R9D10Ddr5MemPanel livePanel(liveCtx);
        QCOMPARE(ll->totalOps, 0u); // Zero ctor I/O!
        QCOMPARE(livePanel.findChild<QLineEdit *>(QStringLiteral("d10SpdBaseEdit"))->text(),
                 QStringLiteral("0xEFA0"));

        livePanel.findChild<QPushButton *>(QStringLiteral("d10SpdReadBtn"))->click();
        QCOMPARE(livePanel.lastError(), 0);
        QVERIFY(livePanel.spdSession().isLoaded());
        QVERIFY(ll->w790Smb0780Touches > 0u);
        QCOMPARE(ll->intelEfa0Touches, 0u);

        // 2. SPR-WS I3C SAI-locked diagnostic on 0 devices found across SPD/PMIC/PMIC-raw/CKD/RCD
        auto sprLl = std::make_shared<MockLowLevel>();
        auto sprEc = std::make_shared<MockEc>();
        auto emptySmb = std::make_shared<MockSmbus>();
        sprLl->intelCpuid = true;
        sprLl->cpuidLeaf1Eax = 0x000806F8u;
        sprLl->pci[pciKey(0u, 0u, 0u, 0x00u)] = 0x09A28086u;

        R9D10Ddr5MemPanel sprPanel(makeMockContext(sprLl, sprEc, emptySmb));
        auto *spdCombo = sprPanel.findChild<QComboBox *>(QStringLiteral("d10SpdAddrCombo"));
        spdCombo->setCurrentIndex(spdCombo->count() - 1); // Auto
        sprPanel.findChild<QPushButton *>(QStringLiteral("d10SpdReadBtn"))->click();
        QCOMPARE(sprPanel.lastError(), -ENXIO);
        QVERIFY(sprPanel.statusText().contains(QStringLiteral("BIOS SAI-locked")));

        auto *pmicCombo = sprPanel.findChild<QComboBox *>(QStringLiteral("d10PmicAddrCombo"));
        pmicCombo->setCurrentIndex(pmicCombo->count() - 1); // Auto
        sprPanel.findChild<QPushButton *>(QStringLiteral("d10PmicReadBtn"))->click();
        QCOMPARE(sprPanel.lastError(), -ENXIO);
        QVERIFY(sprPanel.statusText().contains(QStringLiteral("BIOS SAI-locked")));

        auto *rawCombo = sprPanel.findChild<QComboBox *>(QStringLiteral("d10PmicRawAddrCombo"));
        rawCombo->setCurrentIndex(rawCombo->count() - 1); // Auto
        sprPanel.findChild<QPushButton *>(QStringLiteral("d10PmicRawReadBtn"))->click();
        QCOMPARE(sprPanel.lastError(), -ENXIO);
        QVERIFY(sprPanel.statusText().contains(QStringLiteral("BIOS SAI-locked")));

        QVERIFY(sprPanel.discoverCkdLive());
        QVERIFY(sprPanel.statusText().contains(QStringLiteral("BIOS SAI-locked")));

        QVERIFY(sprPanel.discoverRcdLive());
        QVERIFY(sprPanel.statusText().contains(QStringLiteral("BIOS SAI-locked")));
    }
};

QTEST_MAIN(R9D10GuiTest)
#include "r9_d10_gui_test.moc"
