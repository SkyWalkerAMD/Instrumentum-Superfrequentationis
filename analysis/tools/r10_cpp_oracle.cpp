// SPDX-License-Identifier: GPL-2.0-only
// R10 Track 3 Differential Lockstep Oracle:
// Links directly against gui/core (octool_core) and executes deterministic,
// boundary, and randomized hardware-codec / bus-trace requests over a
// line-delimited stdin/stdout JSONL protocol for bit-for-bit comparison
// against real octool-linux/octool Unicorn x86_64 emulation.
//
// Build (Linux cross-compile syntax check):
//   zig c++ -target x86_64-linux-gnu.2.28 -std=c++11 -O2 -DNDEBUG \
//       -Wall -Wextra -Werror -c analysis/tools/r10_cpp_oracle.cpp
// Build (Windows static Clang linking octool_core):
//   clang++ -std=c++11 -static -O2 -DNDEBUG -Wall -Wextra -Werror \
//       analysis/tools/r10_cpp_oracle.cpp <liboctool_core.a> -o <out.exe>

#include "../../gui/core/r8_hw_transport.h"
#include "../../gui/core/r8_bus_vrm.h"
#include "../../gui/core/r8_new_panels.h"
#include "../../gui/core/r8_unported_panels.h"
#include "../../gui/core/r84_s02a_board_vrm.h"
#include "../../gui/core/r84_s02b_board_eng.h"
#include "../../gui/core/r84_s03_amd_oc.h"
#include "../../gui/core/r84_s04a_intel_ctl.h"
#include "../../gui/core/r84_s04b_xoc_pm_tools.h"
#include "../../gui/core/r84_s05_octvb_vf.h"
#include "../../gui/core/r84_s06_ddr5_mem.h"
#include "../../gui/core/r84_s08_s09_db_bt.h"
#include "../../gui/core/r84_s10_i3c.h"

#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace octool::core;

// ============================================================================
// Formatting & Parsing Helpers
// ============================================================================

static std::string toHexBytes(const std::uint8_t *data, std::size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2u);
    for (std::size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4u) & 0x0Fu]);
        out.push_back(kHex[data[i] & 0x0Fu]);
    }
    return out;
}

static std::vector<std::uint8_t> fromHexBytes(const std::string &hex) {
    std::vector<std::uint8_t> out;
    if (hex == "-" || hex.empty()) return out;
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (std::size_t i = 0; i + 1u < hex.size(); i += 2u) {
        const int hi = nib(hex[i]);
        const int lo = nib(hex[i + 1u]);
        if (hi < 0 || lo < 0) break;
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return out;
}

static std::string fmtDouble(double v) {
    if (!std::isfinite(v)) return "null";
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", v);
    return std::string(buf);
}

static std::uint64_t doubleBits(double v) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static std::uint64_t parseU64(const std::string &s) {
    return static_cast<std::uint64_t>(std::strtoull(s.c_str(), nullptr, 0));
}

static std::int64_t parseI64(const std::string &s) {
    return static_cast<std::int64_t>(std::strtoll(s.c_str(), nullptr, 0));
}

static double parseDouble(const std::string &s) {
    return std::strtod(s.c_str(), nullptr);
}

static std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 4u);
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20u) {
            char b[8];
            std::snprintf(b, sizeof(b), "\\u%04x", static_cast<unsigned>(c));
            out += b;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

// ============================================================================
// Deterministic Virtual Clock & Mock Hardware Transports
// ============================================================================

class MockClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        delays_.push_back(us);
        return 0;
    }
    std::uint64_t now_ = 0;
    std::vector<std::uint32_t> delays_;
};

struct IoLogEntry {
    const char *op;
    std::uint16_t port;
    std::uint32_t val;
};

struct MsrLogEntry {
    const char *op;
    unsigned cpu;
    std::uint32_t reg;
    std::uint64_t val;
};

struct MmioLogEntry {
    const char *op;
    std::uint64_t addr;
    std::uint64_t val;
};

struct SbRmiOpEntry {
    const char *op;
    std::uint8_t addr;
    std::uint8_t reg;
    std::uint8_t val;
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    int checkpoint() const override { return 0; }

    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        (void)width;
        out = 0u;
        // Nuvoton HWM banked access (hwmIndexPort_ + 1)
        if (hwmEnabled_ && port == static_cast<std::uint16_t>(hwmIndexPort_ + 1u)) {
            if (hwmCurReg_ == 0x4Eu) {
                out = hwmCurBank_;
            } else {
                const auto it = hwmRegs_.find(std::make_pair(hwmCurBank_, hwmCurReg_));
                out = (it != hwmRegs_.end()) ? it->second : 0u;
            }
            ioLog_.push_back({"R", port, out});
            return 0;
        }
        // SIO SMBus / SB-RMI port block emulation
        if (sioSmbEnabled_ && port >= sioSmbBase_ && port <= static_cast<std::uint16_t>(sioSmbBase_ + 0x0Fu)) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - sioSmbBase_);
            if (off == 0x09u) {
                out = sioSmbErrStatus_;
            } else if (off == 0x0Eu) {
                out = sioSmbBusyStatus_;
            } else if (off == 0x0Fu) {
                out = sioSmbBank_;
            } else if (off == 0x00u) {
                out = sioSmbData0_;
            } else if (off == 0x01u) {
                out = sioSmbData1_;
            } else if (off == 0x04u) {
                out = 0u;
            } else if (off == 0x0Du) {
                out = sioSmbTsi_;
            } else {
                const auto it = ioPorts_.find(port);
                out = (it != ioPorts_.end()) ? it->second : 0u;
            }
            ioLog_.push_back({"R", port, out});
            return 0;
        }
        const auto it = ioPorts_.find(port);
        out = (it != ioPorts_.end()) ? it->second : 0u;
        ioLog_.push_back({"R", port, out});
        return 0;
    }

    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        (void)width;
        ioLog_.push_back({"W", port, value});
        if (hwmEnabled_) {
            if (port == hwmIndexPort_) {
                hwmCurReg_ = static_cast<std::uint8_t>(value & 0xFFu);
                return 0;
            }
            if (port == static_cast<std::uint16_t>(hwmIndexPort_ + 1u)) {
                if (hwmCurReg_ == 0x4Eu) {
                    hwmCurBank_ = static_cast<std::uint8_t>(value & 0xFFu);
                } else {
                    hwmRegs_[std::make_pair(hwmCurBank_, hwmCurReg_)] =
                        static_cast<std::uint8_t>(value & 0xFFu);
                }
                return 0;
            }
        }
        if (sioSmbEnabled_ && port >= sioSmbBase_ && port <= static_cast<std::uint16_t>(sioSmbBase_ + 0x0Fu)) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - sioSmbBase_);
            if (off == 0x0Fu) sioSmbBank_ = static_cast<std::uint8_t>(value & 0x03u);
            else if (off == 0x05u) sioSmbSlave_ = static_cast<std::uint8_t>(value & 0xFFu);
            else if (off == 0x03u) sioSmbCmd_ = static_cast<std::uint8_t>(value & 0xFFu);
            else if (off == 0x02u) sioSmbProto_ = static_cast<std::uint8_t>(value & 0xFFu);
            else if (off == 0x00u) sioSmbData0_ = static_cast<std::uint8_t>(value & 0xFFu);
            else if (off == 0x01u) sioSmbData1_ = static_cast<std::uint8_t>(value & 0xFFu);
            else if (off == 0x0Du) sioSmbTsi_ = static_cast<std::uint8_t>(value & 0xFFu);
            else if (off == 0x04u && (value & 0x80u) != 0u && sbrmiMode_) {
                if (sioSmbProto_ == 0x08u) {
                    sbrmiRegs_[sioSmbCmd_] = sioSmbData0_;
                    sbrmiLog_.push_back({"W", static_cast<std::uint8_t>(sioSmbSlave_ & 0xFEu),
                                         sioSmbCmd_, sioSmbData0_});
                } else if (sioSmbProto_ == 0x00u) {
                    const auto it = sbrmiRegs_.find(sioSmbCmd_);
                    sioSmbData0_ = (it != sbrmiRegs_.end()) ? it->second : 0u;
                    sbrmiLog_.push_back({"R", static_cast<std::uint8_t>(sioSmbSlave_ & 0xFEu),
                                         sioSmbCmd_, sioSmbData0_});
                }
            }
            return 0;
        }
        ioPorts_[port] = value;
        return 0;
    }

    int ecRead(std::uint8_t index, std::uint8_t &out) override {
        (void)index;
        out = 0u;
        return 0;
    }
    int ecWrite(std::uint8_t index, std::uint8_t value) override {
        (void)index;
        (void)value;
        return 0;
    }

    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        (void)width;
        const auto it = mmio_.find(phys);
        out = (it != mmio_.end()) ? it->second : 0ULL;
        mmioLog_.push_back({"R", phys, out});
        return 0;
    }
    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        (void)width;
        mmio_[phys] = value;
        mmioLog_.push_back({"W", phys, value});
        return 0;
    }

    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        (void)bus; (void)dev; (void)fn; (void)off; (void)width;
        out = 0u;
        return 0;
    }
    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        (void)bus; (void)dev; (void)fn; (void)off; (void)width; (void)value;
        return 0;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        const auto it = msr_.find(reg);
        out = (it != msr_.end()) ? it->second : 0ULL;
        msrLog_.push_back({"R", cpu, reg, out});
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        msrLog_.push_back({"W", cpu, reg, value});
        if (!preserveMsrOnWrite_ || reg != 0x150u) {
            msr_[reg] = value;
        }
        return 0;
    }

    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        (void)cpu; (void)leaf; (void)subleaf;
        return CpuIdReply();
    }
    R8Clock &clock() override { return clock_; }

    MockClock clock_;
    bool hwmEnabled_ = false;
    std::uint16_t hwmIndexPort_ = 0x295u;
    std::uint8_t hwmCurBank_ = 0u;
    std::uint8_t hwmCurReg_ = 0u;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> hwmRegs_;

    bool sioSmbEnabled_ = false;
    bool sbrmiMode_ = false;
    std::uint16_t sioSmbBase_ = 0x0B20u;
    std::uint8_t sioSmbBank_ = 0u;
    std::uint8_t sioSmbSlave_ = 0u;
    std::uint8_t sioSmbCmd_ = 0u;
    std::uint8_t sioSmbProto_ = 0u;
    std::uint8_t sioSmbData0_ = 0u;
    std::uint8_t sioSmbData1_ = 0u;
    std::uint8_t sioSmbTsi_ = 0u;
    std::uint8_t sioSmbErrStatus_ = 0x00u;
    std::uint8_t sioSmbBusyStatus_ = 0x02u;
    std::map<std::uint8_t, std::uint8_t> sbrmiRegs_;
    std::vector<SbRmiOpEntry> sbrmiLog_;

    std::map<std::uint16_t, std::uint32_t> ioPorts_;
    std::map<std::uint64_t, std::uint64_t> mmio_;
    std::map<std::uint32_t, std::uint64_t> msr_;
    bool preserveMsrOnWrite_ = false;

    std::vector<IoLogEntry> ioLog_;
    std::vector<MmioLogEntry> mmioLog_;
    std::vector<MsrLogEntry> msrLog_;
};

struct EcLogEntry {
    const char *op;
    std::uint8_t bank;
    std::uint8_t off;
    std::uint8_t val;
};

struct SmbLogEntry {
    std::string op;
    std::uint8_t addr;
    std::uint8_t reg;
    std::uint32_t val;
    std::string hex;
};

class MockEcTransport final : public R8EcTransport {
public:
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        if (ecSmbMailboxEnabled_ && bank == 0u && offset == 0x01u) {
            out = 0x80u; // mailbox done
            return 0;
        }
        const auto it = ram_.find(std::make_pair(bank, offset));
        out = (it != ram_.end()) ? it->second : 0u;
        log_.push_back({"R", bank, offset, out});
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ram_[std::make_pair(bank, offset)] = value;
        log_.push_back({"W", bank, offset, value});
        if (ecSmbMailboxEnabled_ && bank == 0u && offset == 0x00u) {
            handleEcSmbOpcode(value);
        }
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t hi = 0u, lo = 0u;
        readEcRamByte(bank, offset, hi);
        readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), lo);
        out = static_cast<std::uint16_t>((static_cast<unsigned>(hi) << 8u) | lo);
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        writeEcRamByte(bank, offset, static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
        writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), static_cast<std::uint8_t>(value & 0xFFu));
        return 0;
    }
    int stopEc() override {
        ++stopCount_;
        return 0;
    }
    int startEc() override {
        ++startCount_;
        return 0;
    }
    int readEcI2c(std::uint8_t addr, std::uint8_t reg, std::uint8_t *buf, std::size_t len) override {
        (void)addr; (void)reg;
        if (buf && len > 0u) std::memset(buf, 0, len);
        return 0;
    }
    int writeEcI2c(std::uint8_t addr, std::uint8_t reg, const std::uint8_t *buf, std::size_t len) override {
        i2cWrites_.push_back({"WI2C", addr, reg, static_cast<std::uint32_t>(len), toHexBytes(buf, len)});
        return 0;
    }

    void handleEcSmbOpcode(std::uint8_t op) {
        const std::uint8_t addr = ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0x02))];
        const std::uint8_t reg = ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0x03))];
        if (op == 0x06u) { // WriteByte
            const std::uint8_t v = ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0x04))];
            smbBytes_[std::make_pair(addr, reg)] = v;
            smbLog_.push_back({"WB", addr, reg, v, ""});
        } else if (op == 0x07u) { // ReadByte
            const std::uint8_t v = smbBytes_[std::make_pair(addr, reg)];
            ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0x04))] = v;
            smbLog_.push_back({"RB", addr, reg, v, ""});
        } else if (op == 0x08u) { // WriteWord
            const std::uint16_t w = static_cast<std::uint16_t>(
                ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0x04))] |
                (static_cast<unsigned>(ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0x05))]) << 8u));
            smbWords_[std::make_pair(addr, reg)] = w;
            smbLog_.push_back({"WW", addr, reg, w, ""});
        } else if (op == 0x09u) { // ReadWord
            const std::uint16_t w = smbWords_[std::make_pair(addr, reg)];
            ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0x04))] = static_cast<std::uint8_t>(w & 0xFFu);
            ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0x05))] = static_cast<std::uint8_t>((w >> 8u) & 0xFFu);
            smbLog_.push_back({"RW", addr, reg, w, ""});
        } else if (op == 0x0Au) { // WriteBlock
            const std::uint8_t len = ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0x24))];
            std::vector<std::uint8_t> buf(len, 0u);
            for (std::size_t i = 0; i < len; ++i) {
                buf[i] = ram_[std::make_pair(std::uint8_t(0), static_cast<std::uint8_t>(0x04u + i))];
            }
            if (reg == 0xCDu && buf.size() >= 2u && buf[0] == 0x00u) {
                lastMfrSub_ = buf[1];
            }
            smbLog_.push_back({"WBLK", addr, reg, len, toHexBytes(buf.data(), buf.size())});
        } else if (op == 0x0Bu) { // ReadBlock
            const std::uint8_t len = ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0x24))];
            std::vector<std::uint8_t> buf(len, 0u);
            if (reg == 0xCDu) {
                const auto it = mfrSubBlocks_.find(lastMfrSub_);
                if (it != mfrSubBlocks_.end()) {
                    for (std::size_t i = 0; i < len && i < it->second.size(); ++i) buf[i] = it->second[i];
                }
            }
            for (std::size_t i = 0; i < len; ++i) {
                ram_[std::make_pair(std::uint8_t(0), static_cast<std::uint8_t>(0x04u + i))] = buf[i];
            }
            smbLog_.push_back({"RBLK", addr, reg, len, toHexBytes(buf.data(), buf.size())});
        }
    }

    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> ram_;
    std::vector<EcLogEntry> log_;
    unsigned stopCount_ = 0;
    unsigned startCount_ = 0;
    bool ecSmbMailboxEnabled_ = false;
    std::uint8_t lastMfrSub_ = 0u;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> smbBytes_;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint16_t> smbWords_;
    std::map<std::uint8_t, std::vector<std::uint8_t>> mfrSubBlocks_;
    std::vector<SmbLogEntry> smbLog_;
    std::vector<SmbLogEntry> i2cWrites_;
};

class MockSmbusTransport final : public R8SmbusI2cTransport {
public:
    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag) override {
        (void)address;
        if (diag) *diag = R8BusStatus();
        return R8BusProbeStatus::Hit;
    }
    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        if (!readQueue_.empty()) {
            out = readQueue_.front();
            readQueue_.pop_front();
        } else {
            const auto it = bytes_.find(std::make_pair(address, command));
            out = (it != bytes_.end()) ? it->second : 0u;
        }
        log_.push_back({"RB", address, command, out, ""});
        return 0;
    }
    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        bytes_[std::make_pair(address, command)] = value;
        log_.push_back({"WB", address, command, value, ""});
        return 0;
    }
    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        const auto it = words_.find(std::make_pair(address, command));
        out = (it != words_.end()) ? it->second : 0u;
        log_.push_back({"RW", address, command, out, ""});
        return 0;
    }
    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        words_[std::make_pair(address, command)] = value;
        log_.push_back({"WW", address, command, value, ""});
        return 0;
    }
    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        const std::uint8_t reg = (cmd && cmdLen > 0u) ? cmd[0] : 0u;
        std::memset(out, 0, outLen);
        const auto it = blocks_.find(std::make_pair(address, reg));
        if (it != blocks_.end()) {
            for (std::size_t i = 0; i < outLen && i < it->second.size(); ++i) {
                out[i] = it->second[i];
            }
        }
        log_.push_back({"RBLK", address, reg, static_cast<std::uint32_t>(outLen), toHexBytes(out, outLen)});
        return 0;
    }
    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus();
        const std::uint8_t reg = (cmd && cmdLen > 0u) ? cmd[0] : 0u;
        blocks_[std::make_pair(address, reg)] = std::vector<std::uint8_t>(data, data + dataLen);
        log_.push_back({"WBLK", address, reg, static_cast<std::uint32_t>(dataLen), toHexBytes(data, dataLen)});
        return 0;
    }
    int resetController() override { return 0; }

    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> bytes_;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint16_t> words_;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::vector<std::uint8_t>> blocks_;
    std::deque<std::uint8_t> readQueue_;
    std::vector<SmbLogEntry> log_;
};

class MockSioTransport final : public IR84SioTransport {
public:
    int readConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t &out) override {
        (void)ldn; (void)reg;
        out = 0u;
        return 0;
    }
    int writeConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t val) override {
        (void)ldn; (void)reg; (void)val;
        return 0;
    }
    int readHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t &out) override {
        const auto it = hwm_.find(std::make_pair(bank, reg));
        out = (it != hwm_.end()) ? it->second : 0u;
        hwmLog_.push_back({"R", bank, reg, out});
        return 0;
    }
    int writeHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t val) override {
        hwm_[std::make_pair(bank, reg)] = val;
        hwmLog_.push_back({"W", bank, reg, val});
        return 0;
    }
    std::uint16_t smbBase() const override { return smbBase_; }
    int readSioSmbCfg(std::uint8_t offset, std::uint8_t &out) override { (void)offset; out = 0u; return 0; }
    int writeSioSmbCfg(std::uint8_t offset, std::uint8_t val) override { (void)offset; (void)val; return 0; }
    int readSioSmbByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) override { (void)addr; (void)reg; out = 0u; return 0; }
    int writeSioSmbByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t val) override { (void)addr; (void)reg; (void)val; return 0; }
    int readSioSmbWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t &out) override { (void)addr; (void)reg; out = 0u; return 0; }
    int writeSioSmbWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t val) override { (void)addr; (void)reg; (void)val; return 0; }
    int readSioSmbBlock4(std::uint8_t addr, std::uint8_t reg, std::uint32_t &out) override { (void)addr; (void)reg; out = 0u; return 0; }
    int scanSioSmbAddresses(std::vector<std::uint8_t> &addrsOut) override { addrsOut.clear(); return 0; }

    std::uint16_t smbBase_ = 0x0B20u;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> hwm_;
    std::vector<EcLogEntry> hwmLog_;
};

struct SmuCallEntry {
    const char *kind;
    std::uint32_t cmd;
    std::uint64_t arg;
};

class MockAmdSmuTransport final : public R8AmdSmuTransport {
public:
    R8AmdSmuReply biosSmuCmd(std::uint8_t cmd, std::uint64_t arg) override {
        log_.push_back({"bios", cmd, arg});
        R8AmdSmuReply r;
        r.smuStatus = 0x01u;
        r.data = 1u;
        return r;
    }
    R8AmdSmuReply mp1SmuCmd(std::uint8_t cmd, std::uint32_t arg) override {
        log_.push_back({"mp1", cmd, arg});
        R8AmdSmuReply r;
        r.smuStatus = 0x01u;
        r.data = 1u;
        return r;
    }
    R8AmdSmuReply testSmcCmd(std::uint32_t arg, std::uint32_t cmd, bool flag) override {
        (void)flag;
        log_.push_back({"test", cmd, arg});
        R8AmdSmuReply r;
        r.smuStatus = 0x01u;
        r.data = 1u;
        return r;
    }
    int setOcMode(bool enable) override { (void)enable; return 0; }
    int setOcVidMv(int mv) override { (void)mv; return 0; }
    int setAllCoreFreqMhz(int mhz) override { (void)mhz; return 0; }
    int setPerCcxFreqMhz(int ccx, int mhz) override { (void)ccx; (void)mhz; return 0; }
    int setPerCoreFreqMhz(int ccd, int ccx, int core, int mhz) override {
        (void)ccd; (void)ccx; (void)core; (void)mhz; return 0;
    }
    int setPboFmaxOffset(std::uint32_t offsetMhz) override { (void)offsetMhz; return 0; }
    int setCurveOptAllCore(int value) override { (void)value; return 0; }
    int setCurveOptPerCore(int ccd, int core, int value) override { (void)ccd; (void)core; (void)value; return 0; }
    int toggleDynamicMem(bool enable) override { (void)enable; return 0; }
    int flushCacheX3d() override { return 0; }

    std::vector<SmuCallEntry> log_;
};

class MockI3cUartTransport final : public R8I3cUartTransport {
public:
    std::vector<R8UsbSerialDevice> enumerateDevices() override {
        return {R8UsbSerialDevice("/dev/mock_i3c", "0483", "5740")};
    }
    int openPort(const std::string &devPath, std::uint32_t baudRate, std::uint32_t timeoutMs) override {
        (void)devPath; (void)baudRate; (void)timeoutMs;
        connected_ = true;
        return 0;
    }
    void closePort() override { connected_ = false; }
    bool isConnected() const override { return connected_; }
    int send64(const std::uint8_t frame[64]) override {
        R8I3cFrame64 f;
        std::memcpy(f.data(), frame, 64u);
        sentFrames_.push_back(f);
        if (autoAck_) {
            R8I3cFrame64 ack;
            ack.fill(0u);
            ack[0] = 'a'; ack[1] = 'r'; ack[2] = 'b';
            ack[4] = frame[4];
            if (frame[4] == 0x28u && hasStatus16_) {
                std::memcpy(&ack[11], status16_, 16u);
            }
            rxFrames_.push_back(ack);
        }
        return 64;
    }
    int receive64(std::uint8_t out[64], std::size_t maxLen) override {
        if (rxFrames_.empty()) return 0;
        const R8I3cFrame64 f = rxFrames_.front();
        rxFrames_.pop_front();
        const std::size_t n = maxLen < 64u ? maxLen : 64u;
        std::memcpy(out, f.data(), n);
        return static_cast<int>(n);
    }
    R8Clock &clock() override { return clock_; }

    MockClock clock_;
    bool connected_ = true;
    bool autoAck_ = true;
    bool hasStatus16_ = false;
    std::uint8_t status16_[16] = {};
    std::vector<R8I3cFrame64> sentFrames_;
    std::deque<R8I3cFrame64> rxFrames_;
};

// ============================================================================
// JSON Trace Serializers
// ============================================================================

static void appendSmbLogJson(std::ostringstream &os, const std::vector<SmbLogEntry> &log) {
    os << "[";
    for (std::size_t i = 0; i < log.size(); ++i) {
        if (i) os << ",";
        os << "[\"" << log[i].op << "\"," << static_cast<unsigned>(log[i].addr)
           << "," << static_cast<unsigned>(log[i].reg) << "," << log[i].val;
        if (!log[i].hex.empty()) os << ",\"" << log[i].hex << "\"";
        os << "]";
    }
    os << "]";
}

static void appendEcLogJson(std::ostringstream &os, const std::vector<EcLogEntry> &log, bool writesOnly) {
    os << "[";
    bool first = true;
    for (std::size_t i = 0; i < log.size(); ++i) {
        if (writesOnly && log[i].op[0] != 'W') continue;
        if (!first) os << ",";
        first = false;
        os << "[\"" << log[i].op << "\"," << static_cast<unsigned>(log[i].bank)
           << "," << static_cast<unsigned>(log[i].off) << "," << static_cast<unsigned>(log[i].val) << "]";
    }
    os << "]";
}

static void appendMsrWritesJson(std::ostringstream &os, const std::vector<MsrLogEntry> &log) {
    os << "[";
    bool first = true;
    for (std::size_t i = 0; i < log.size(); ++i) {
        if (log[i].op[0] != 'W') continue;
        if (!first) os << ",";
        first = false;
        const std::uint32_t eax = static_cast<std::uint32_t>(log[i].val & 0xFFFFFFFFULL);
        const std::uint32_t edx = static_cast<std::uint32_t>((log[i].val >> 32u) & 0xFFFFFFFFULL);
        os << "[" << log[i].cpu << "," << log[i].reg << "," << eax << "," << edx << "]";
    }
    os << "]";
}

static void appendIoLogJson(std::ostringstream &os, const std::vector<IoLogEntry> &log, std::uint16_t base) {
    os << "[";
    bool first = true;
    for (std::size_t i = 0; i < log.size(); ++i) {
        if (log[i].port < base || log[i].port > static_cast<std::uint16_t>(base + 0x0Fu)) continue;
        if (!first) os << ",";
        first = false;
        os << "[\"" << log[i].op << "\"," << static_cast<unsigned>(log[i].port - base)
           << "," << (log[i].val & 0xFFu) << "]";
    }
    os << "]";
}

static void appendMmioWritesJson(std::ostringstream &os, const std::vector<MmioLogEntry> &log) {
    os << "[";
    bool first = true;
    for (std::size_t i = 0; i < log.size(); ++i) {
        if (log[i].op[0] != 'W') continue;
        if (!first) os << ",";
        first = false;
        os << "[" << log[i].addr << "," << (log[i].val & 0xFFFFFFFFULL) << "]";
    }
    os << "]";
}

// ============================================================================
// Request Dispatcher Covering All 8 Lockstep Families
// ============================================================================

static std::string handleRequest(const std::vector<std::string> &tok) {
    if (tok.size() < 2u) return "{\"ok\":false,\"err\":\"bad_request\"}";
    const std::string &id = tok[0];
    const std::string &op = tok[1];

    std::ostringstream os;
    os << "{\"id\":" << id << ",\"op\":\"" << jsonEscape(op) << "\",";

    // ------------------------------------------------------------------------
    // FAMILY 1: VRMs (vrm3701, vrm2825, vrm2901, vrm2940, vrm132, vrm192c)
    // ------------------------------------------------------------------------
    if (op == "f1.vrm3701_rd_ocp1" && tok.size() >= 4u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t raw = static_cast<std::uint8_t>(parseU64(tok[3]));
        MockSmbusTransport smb;
        MockEcTransport ec;
        smb.bytes_[std::make_pair(addr, std::uint8_t(0x64))] = raw;
        R8Vrm3701 vrm(R8Vrm2308BusMode::Ec, &smb, &ec, addr, R8ExecutionMode::SafeHardwareWrite);
        const R8VrmTransferResult r = vrm.readOcp(1u);
        os << "\"ok\":true,\"err\":" << r.error << ",\"amps\":" << fmtDouble(r.scaledValue) << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f1.vrm3701_wr_ocp1" && tok.size() >= 4u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const double amps = parseDouble(tok[3]);
        MockSmbusTransport smb;
        MockEcTransport ec;
        R8Vrm3701 vrm(R8Vrm2308BusMode::Ec, &smb, &ec, addr, R8ExecutionMode::SafeHardwareWrite);
        const R8VrmTransferResult r = vrm.writeOcp(1u, amps);
        os << "\"ok\":true,\"err\":" << r.error << ",\"raw\":" << r.rawValue << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f1.vrm3701_wr_vcore" && tok.size() >= 7u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const unsigned rail = static_cast<unsigned>(parseU64(tok[3]));
        const int mv = static_cast<int>(parseI64(tok[4]));
        const std::uint16_t initCf = static_cast<std::uint16_t>(parseU64(tok[5]));
        const int replay = static_cast<int>(parseI64(tok[6]));
        MockSmbusTransport smb;
        MockEcTransport ec;
        smb.words_[std::make_pair(addr, std::uint8_t(0xCF))] = initCf;
        R8Vrm3701 vrm(R8Vrm2308BusMode::Ec, &smb, &ec, addr,
                      replay ? R8ExecutionMode::FaithfulElfReplay : R8ExecutionMode::SafeHardwareWrite);
        const R8VrmTransferResult r = vrm.writeVcore(rail, mv);
        os << "\"ok\":true,\"err\":" << r.error
           << ",\"final_21\":" << smb.words_[std::make_pair(addr, std::uint8_t(0x21))]
           << ",\"final_cf\":" << smb.words_[std::make_pair(addr, std::uint8_t(0xCF))]
           << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f1.vrm3701_rd_vcore" && tok.size() >= 6u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const unsigned rail = static_cast<unsigned>(parseU64(tok[3]));
        const std::uint16_t rawCf = static_cast<std::uint16_t>(parseU64(tok[4]));
        const std::uint16_t raw21 = static_cast<std::uint16_t>(parseU64(tok[5]));
        MockSmbusTransport smb;
        MockEcTransport ec;
        smb.words_[std::make_pair(addr, std::uint8_t(0xCF))] = rawCf;
        smb.words_[std::make_pair(addr, std::uint8_t(0x21))] = raw21;
        R8Vrm3701 vrm(R8Vrm2308BusMode::Ec, &smb, &ec, addr, R8ExecutionMode::SafeHardwareWrite);
        const R8VrmTransferResult r = vrm.readVcore(rail);
        os << "\"ok\":true,\"err\":" << r.error << ",\"mv\":" << static_cast<int>(r.scaledValue) << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f1.vrm2825_rd_vcore" && tok.size() >= 5u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint16_t w5f = static_cast<std::uint16_t>(parseU64(tok[3]));
        const std::uint16_t w21 = static_cast<std::uint16_t>(parseU64(tok[4]));
        MockSmbusTransport smb;
        MockEcTransport ec;
        smb.words_[std::make_pair(addr, std::uint8_t(0x5F))] = w5f;
        smb.words_[std::make_pair(addr, std::uint8_t(0x21))] = w21;
        R8Vrm2825 vrm(&smb, &ec, addr, R8ExecutionMode::SafeHardwareWrite);
        const R8VrmTransferResult r = vrm.readVcore(1u);
        os << "\"ok\":true,\"err\":" << r.error << ",\"mv\":" << static_cast<int>(r.scaledValue) << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f1.vrm2825_wr_vcore" && tok.size() >= 6u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint16_t w5f = static_cast<std::uint16_t>(parseU64(tok[3]));
        const std::uint16_t w21 = static_cast<std::uint16_t>(parseU64(tok[4]));
        const int mv = static_cast<int>(parseI64(tok[5]));
        MockSmbusTransport smb;
        MockEcTransport ec;
        smb.words_[std::make_pair(addr, std::uint8_t(0x5F))] = w5f;
        smb.words_[std::make_pair(addr, std::uint8_t(0x21))] = w21;
        R8Vrm2825 vrm(&smb, &ec, addr, R8ExecutionMode::SafeHardwareWrite);
        const R8VrmTransferResult r = vrm.writeVcore(1u, mv);
        os << "\"ok\":true,\"err\":" << r.error
           << ",\"final_5f\":" << smb.words_[std::make_pair(addr, std::uint8_t(0x5F))]
           << ",\"final_21\":" << smb.words_[std::make_pair(addr, std::uint8_t(0x21))]
           << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f1.vrm2825_aux" && tok.size() >= 6u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint16_t w76 = static_cast<std::uint16_t>(parseU64(tok[3]));
        const std::uint16_t w2b = static_cast<std::uint16_t>(parseU64(tok[4]));
        const std::uint16_t w24 = static_cast<std::uint16_t>(parseU64(tok[5]));
        MockSmbusTransport smb;
        MockEcTransport ec;
        smb.words_[std::make_pair(addr, std::uint8_t(0x76))] = w76;
        smb.words_[std::make_pair(addr, std::uint8_t(0x2B))] = w2b;
        smb.words_[std::make_pair(addr, std::uint8_t(0x24))] = w24;
        R8Vrm2825 vrm(&smb, &ec, addr, R8ExecutionMode::SafeHardwareWrite);
        const R8VrmTransferResult ro = vrm.readOcp(1u);
        const R8VrmTransferResult rn = vrm.readVmin();
        const R8VrmTransferResult rx = vrm.readVmax();
        os << "\"ok\":true,\"ocp\":" << static_cast<int>(ro.scaledValue)
           << ",\"vmin\":" << static_cast<int>(rn.scaledValue)
           << ",\"vmax\":" << static_cast<int>(rx.scaledValue) << "}";
        return os.str();
    }
    if (op == "f1.vrm2901_rd_vcore" && tok.size() >= 6u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const bool halo = parseI64(tok[3]) != 0;
        const std::uint16_t w62 = static_cast<std::uint16_t>(parseU64(tok[4]));
        const std::uint16_t w21 = static_cast<std::uint16_t>(parseU64(tok[5]));
        MockSmbusTransport smb;
        MockEcTransport ec;
        smb.words_[std::make_pair(addr, std::uint8_t(0x62))] = w62;
        smb.words_[std::make_pair(addr, std::uint8_t(0x21))] = w21;
        R8Vrm2901 vrm(&smb, &ec, halo, addr, R8ExecutionMode::SafeHardwareWrite);
        const R8VrmTransferResult r = vrm.readVcore(1u);
        os << "\"ok\":true,\"err\":" << r.error << ",\"mv\":" << static_cast<int>(r.scaledValue) << "}";
        return os.str();
    }
    if (op == "f1.vrm2901_wr_vcore" && tok.size() >= 7u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const bool halo = parseI64(tok[3]) != 0;
        const std::uint16_t w62 = static_cast<std::uint16_t>(parseU64(tok[4]));
        const std::uint16_t w21 = static_cast<std::uint16_t>(parseU64(tok[5]));
        const int mv = static_cast<int>(parseI64(tok[6]));
        MockSmbusTransport smb;
        MockEcTransport ec;
        smb.words_[std::make_pair(addr, std::uint8_t(0x62))] = w62;
        smb.words_[std::make_pair(addr, std::uint8_t(0x21))] = w21;
        R8Vrm2901 vrm(&smb, &ec, halo, addr, R8ExecutionMode::SafeHardwareWrite);
        const R8VrmTransferResult r = vrm.writeVcore(1u, mv);
        os << "\"ok\":true,\"err\":" << r.error
           << ",\"final_62\":" << smb.words_[std::make_pair(addr, std::uint8_t(0x62))]
           << ",\"final_21\":" << smb.words_[std::make_pair(addr, std::uint8_t(0x21))] << "}";
        return os.str();
    }
    if (op == "f1.vrm2940_wr_vcore" && tok.size() >= 7u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint16_t w21 = static_cast<std::uint16_t>(parseU64(tok[3]));
        const std::uint16_t we4 = static_cast<std::uint16_t>(parseU64(tok[4]));
        const int mv = static_cast<int>(parseI64(tok[5]));
        const int replay = static_cast<int>(parseI64(tok[6]));
        MockSmbusTransport smb;
        smb.words_[std::make_pair(addr, std::uint8_t(0x21))] = w21;
        smb.words_[std::make_pair(addr, std::uint8_t(0xE4))] = we4;
        const s02a::S02aStatus st = s02a::Vrm2940::writeVcoreMv(
            smb, addr, mv, replay ? s02a::S02aExecMode::FaithfulElfReplay : s02a::S02aExecMode::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << st.error
           << ",\"final_21\":" << smb.words_[std::make_pair(addr, std::uint8_t(0x21))]
           << ",\"final_e4\":" << smb.words_[std::make_pair(addr, std::uint8_t(0xE4))]
           << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f1.vrm2940_rd" && tok.size() >= 6u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint16_t w21 = static_cast<std::uint16_t>(parseU64(tok[3]));
        const std::uint16_t w1b = static_cast<std::uint16_t>(parseU64(tok[4]));
        const std::uint16_t wee = static_cast<std::uint16_t>(parseU64(tok[5]));
        const std::uint16_t we4 = (tok.size() >= 7u) ? static_cast<std::uint16_t>(parseU64(tok[6])) : 0x0020u;
        MockSmbusTransport smb;
        smb.words_[std::make_pair(addr, std::uint8_t(0xE4))] = we4;
        smb.words_[std::make_pair(addr, std::uint8_t(0x21))] = w21;
        smb.words_[std::make_pair(addr, std::uint8_t(0x1B))] = w1b;
        smb.words_[std::make_pair(addr, std::uint8_t(0xEE))] = wee;
        int mv = 0, ll = 0, ocp = 0;
        (void)s02a::Vrm2940::readVcoreMv(smb, addr, mv);
        (void)s02a::Vrm2940::readLoadline(smb, addr, ll);
        (void)s02a::Vrm2940::readOcp1(smb, addr, ocp);
        os << "\"ok\":true,\"mv\":" << mv << ",\"ll\":" << ll << ",\"ocp\":" << ocp << "}";
        return os.str();
    }
    if (op == "f1.vrm2940_wr_ll" && tok.size() >= 5u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint16_t w1b = static_cast<std::uint16_t>(parseU64(tok[3]));
        const int lvl = static_cast<int>(parseI64(tok[4]));
        MockSmbusTransport smb;
        smb.words_[std::make_pair(addr, std::uint8_t(0x1B))] = w1b;
        const s02a::S02aStatus st = s02a::Vrm2940::setLoadline(smb, addr, lvl);
        os << "\"ok\":true,\"err\":" << st.error
           << ",\"final_1b\":" << smb.words_[std::make_pair(addr, std::uint8_t(0x1B))] << "}";
        return os.str();
    }
    if (op == "f1.vrm132_telem" && tok.size() >= 9u) {
        const std::uint16_t r8b = static_cast<std::uint16_t>(parseU64(tok[2]));
        const std::uint16_t r8c = static_cast<std::uint16_t>(parseU64(tok[3]));
        const std::uint16_t r96 = static_cast<std::uint16_t>(parseU64(tok[4]));
        const std::uint16_t r8d = static_cast<std::uint16_t>(parseU64(tok[5]));
        const std::uint16_t r88 = static_cast<std::uint16_t>(parseU64(tok[6]));
        const std::uint16_t r89 = static_cast<std::uint16_t>(parseU64(tok[7]));
        const std::uint16_t r97 = static_cast<std::uint16_t>(parseU64(tok[8]));
        const R84VrmTelemetry t = R84VrmReadSaController::computeVrm132Telemetry(
            r8b, r8c, r96, r8d, r88, r89, r97);
        os << "\"ok\":true,\"vout\":" << fmtDouble(t.voutMv)
           << ",\"iout\":" << fmtDouble(t.ioutA)
           << ",\"pout\":" << fmtDouble(t.poutW)
           << ",\"temp\":" << fmtDouble(t.tempC)
           << ",\"vin\":" << fmtDouble(t.vinMv)
           << ",\"iin\":" << fmtDouble(t.iinA)
           << ",\"pin\":" << fmtDouble(t.pinW) << "}";
        return os.str();
    }
    if (op == "f1.vrm192c_read" && tok.size() >= 8u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t voutMode = static_cast<std::uint8_t>(parseU64(tok[3]));
        const std::uint16_t rawVmin = static_cast<std::uint16_t>(parseU64(tok[4]));
        const std::uint16_t rawVmax = static_cast<std::uint16_t>(parseU64(tok[5]));
        const std::uint16_t rawGll = static_cast<std::uint16_t>(parseU64(tok[6]));
        const std::uint16_t rawFreq = static_cast<std::uint16_t>(parseU64(tok[7]));
        const std::uint16_t rawSlew = (tok.size() >= 9u) ? static_cast<std::uint16_t>(parseU64(tok[8])) : 0x0023u;
        MockEcTransport ec;
        MockClock clk;
        ec.ecSmbMailboxEnabled_ = true;
        ec.smbBytes_[std::make_pair(addr, std::uint8_t(0x20))] = voutMode;
        ec.smbWords_[std::make_pair(addr, std::uint8_t(0x2B))] = rawVmin;
        ec.smbWords_[std::make_pair(addr, std::uint8_t(0x24))] = rawVmax;
        ec.smbWords_[std::make_pair(addr, std::uint8_t(0x33))] = rawFreq;
        ec.mfrSubBlocks_[0x07u] = {0u, 0u, static_cast<std::uint8_t>(rawGll & 0xFFu), static_cast<std::uint8_t>(rawGll >> 8u)};
        ec.mfrSubBlocks_[0x01u] = {0u, 0u, 1u, 0u};
        ec.mfrSubBlocks_[0x02u] = {0u, 0u, 0u, 0u};
        ec.mfrSubBlocks_[0x05u] = {0u, 0u, static_cast<std::uint8_t>(rawSlew & 0xFFu), static_cast<std::uint8_t>(rawSlew >> 8u)};
        R8Am5VrmInstanceConfig cfg;
        cfg.address = addr;
        R8Am5VrmController ctrl(&ec, &clk, cfg);
        const R8Am5VrmOpResult res = ctrl.initialize();
        // Extract 0xCD WBLK trace on page 0 (vcore)
        std::vector<std::string> cdWrites;
        for (std::size_t i = 0; i < ec.smbLog_.size(); ++i) {
            if (ec.smbLog_[i].op == "WBLK" && ec.smbLog_[i].reg == 0xCDu) {
                cdWrites.push_back(ec.smbLog_[i].hex);
            }
        }
        os << "\"ok\":true,\"err\":" << res.error
           << ",\"exp\":" << res.state.voutExponent
           << ",\"vmin\":" << res.state.vcore.vMinMv
           << ",\"vmax\":" << res.state.vcore.vMaxMv
           << ",\"gll\":" << fmtDouble(res.state.vcore.gamerLlMOhms)
           << ",\"freq\":" << res.state.vcore.frequencyKhz
           << ",\"slew_up\":" << res.state.vcore.slewUpIdx
           << ",\"slew_dn\":" << res.state.vcore.slewDownIdx
           << ",\"cd_wblk\":[";
        for (std::size_t i = 0; i < cdWrites.size(); ++i) {
            if (i) os << ",";
            os << "\"" << cdWrites[i] << "\"";
        }
        os << "]}";
        return os.str();
    }

    // ------------------------------------------------------------------------
    // FAMILY 2: ASUS_FAN_CTL HWM + v_clamp2 / v_clamp3 / vlatch
    // ------------------------------------------------------------------------
    if (op == "f2.fan_read" && tok.size() >= 20u) {
        const std::uint8_t ch = static_cast<std::uint8_t>(parseU64(tok[2]));
        MockLowLevelBus bus;
        bus.hwmEnabled_ = true;
        bus.hwmIndexPort_ = 0x295u;
        const auto &tbl = s02a::fanChannelTable();
        const std::uint8_t bank = tbl[ch % 7u].bank;
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x00))] = static_cast<std::uint8_t>(parseU64(tok[3]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x02))] = static_cast<std::uint8_t>(parseU64(tok[4]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x03))] = static_cast<std::uint8_t>(parseU64(tok[5]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x04))] = static_cast<std::uint8_t>(parseU64(tok[6]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x09))] = static_cast<std::uint8_t>(parseU64(tok[7]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x1D))] = static_cast<std::uint8_t>(parseU64(tok[8]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x1E))] = static_cast<std::uint8_t>(parseU64(tok[9]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x1F))] = static_cast<std::uint8_t>(parseU64(tok[10]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x35))] = static_cast<std::uint8_t>(parseU64(tok[11]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x36))] = static_cast<std::uint8_t>(parseU64(tok[12]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x37))] = static_cast<std::uint8_t>(parseU64(tok[13]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x38))] = static_cast<std::uint8_t>(parseU64(tok[14]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x66))] = static_cast<std::uint8_t>(parseU64(tok[15]));
        static const std::uint8_t kLiveDuty[7] = {0x01u, 0x03u, 0x11u, 0x13u, 0x15u, 0x17u, 0x29u};
        static const std::uint8_t kLiveTmp[6] = {0x73u, 0x75u, 0x77u, 0x79u, 0x7Bu, 0x7Du};
        bus.hwmRegs_[std::make_pair(std::uint8_t(0), kLiveDuty[ch % 7u])] = static_cast<std::uint8_t>(parseU64(tok[16]));
        bus.hwmRegs_[std::make_pair(std::uint8_t(4), tbl[ch % 7u].rpmHiReg)] = static_cast<std::uint8_t>(parseU64(tok[17]));
        bus.hwmRegs_[std::make_pair(std::uint8_t(4), static_cast<std::uint8_t>(tbl[ch % 7u].rpmHiReg + 1u))] =
            static_cast<std::uint8_t>(parseU64(tok[18]));
        if (ch < 6u) {
            bus.hwmRegs_[std::make_pair(std::uint8_t(0), kLiveTmp[ch])] = static_cast<std::uint8_t>(parseU64(tok[19]));
        } else {
            bus.hwmRegs_[std::make_pair(std::uint8_t(4), std::uint8_t(0xA0))] = static_cast<std::uint8_t>(parseU64(tok[19]));
        }
        s02a::FanChannelSettings cfg;
        s02a::FanLiveTelemetry tele;
        const s02a::S02aStatus s1 = s02a::readFanChannel(bus, 0x295u, ch, cfg, s02a::S02aExecMode::SafeHardwareWrite);
        const s02a::S02aStatus s2 = s02a::readFanTelemetry(bus, 0x295u, ch, tele, s02a::S02aExecMode::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << (s1.error ? s1.error : s2.error)
           << ",\"mode\":" << static_cast<unsigned>(cfg.mode)
           << ",\"manual\":" << static_cast<unsigned>(cfg.manualDuty)
           << ",\"ts0\":" << static_cast<unsigned>(cfg.tempSrc[0])
           << ",\"ts1\":" << static_cast<unsigned>(cfg.tempSrc[1])
           << ",\"ts2\":" << static_cast<unsigned>(cfg.tempSrc[2])
           << ",\"tcomp\":" << (cfg.tempCompEnable ? 1 : 0)
           << ",\"ttol\":" << static_cast<unsigned>(cfg.tempTol)
           << ",\"ctol\":" << static_cast<unsigned>(cfg.critTol)
           << ",\"ctemp\":" << static_cast<unsigned>(cfg.critTemp)
           << ",\"sut\":" << static_cast<unsigned>(cfg.stepUpTime)
           << ",\"sdt\":" << static_cast<unsigned>(cfg.stepDownTime)
           << ",\"suv\":" << static_cast<unsigned>(cfg.stepUpVal)
           << ",\"sdv\":" << static_cast<unsigned>(cfg.stepDownVal)
           << ",\"cden\":" << (cfg.critDutyEnable ? 1 : 0)
           << ",\"cduty\":" << static_cast<unsigned>(cfg.critDuty)
           << ",\"rpm\":" << static_cast<unsigned>(tele.rpm)
           << ",\"src_tmp\":" << tele.sourceTempC
           << ",\"duty_pct\":" << fmtDouble(tele.dutyPercent) << "}";
        return os.str();
    }
    if (op == "f2.fan_write" && tok.size() >= 24u) {
        const std::uint8_t ch = static_cast<std::uint8_t>(parseU64(tok[2]));
        MockLowLevelBus bus;
        bus.hwmEnabled_ = true;
        bus.hwmIndexPort_ = 0x295u;
        const std::uint8_t bank = s02a::fanChannelTable()[ch % 7u].bank;
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x00))] = static_cast<std::uint8_t>(parseU64(tok[3]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x02))] = static_cast<std::uint8_t>(parseU64(tok[4]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x1D))] = static_cast<std::uint8_t>(parseU64(tok[5]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x1E))] = static_cast<std::uint8_t>(parseU64(tok[6]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x1F))] = static_cast<std::uint8_t>(parseU64(tok[7]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x36))] = static_cast<std::uint8_t>(parseU64(tok[8]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x38))] = static_cast<std::uint8_t>(parseU64(tok[9]));
        bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x66))] = static_cast<std::uint8_t>(parseU64(tok[10]));
        s02a::FanChannelSettings cfg;
        cfg.mode = static_cast<std::uint8_t>(parseU64(tok[11]));
        cfg.manualDuty = static_cast<std::uint8_t>(parseU64(tok[12]));
        cfg.tempSrc[0] = static_cast<std::uint8_t>(parseU64(tok[13]));
        cfg.tempSrc[1] = static_cast<std::uint8_t>(parseU64(tok[14]));
        cfg.tempSrc[2] = static_cast<std::uint8_t>(parseU64(tok[15]));
        cfg.tempCompEnable = (parseU64(tok[16]) != 0u);
        cfg.tempTol = static_cast<std::uint8_t>(parseU64(tok[17]));
        cfg.critTol = static_cast<std::uint8_t>(parseU64(tok[18]));
        cfg.critTemp = static_cast<std::uint8_t>(parseU64(tok[19]));
        cfg.stepUpTime = static_cast<std::uint8_t>(parseU64(tok[20]));
        cfg.stepDownTime = static_cast<std::uint8_t>(parseU64(tok[21]));
        cfg.stepUpVal = static_cast<std::uint8_t>(parseU64(tok[22]));
        cfg.stepDownVal = static_cast<std::uint8_t>(parseU64(tok[23]));
        cfg.critDutyEnable = (tok.size() >= 25u) ? (parseU64(tok[24]) != 0u) : false;
        cfg.critDuty = (tok.size() >= 26u) ? static_cast<std::uint8_t>(parseU64(tok[25])) : 0u;
        cfg.smartFan4Enable = (cfg.mode == 4u);
        const s02a::S02aStatus st = s02a::applyFanChannel(bus, 0x295u, ch, cfg, s02a::S02aExecMode::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << st.error
           << ",\"r00\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x00))])
           << ",\"r02\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x02))])
           << ",\"r03\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x03))])
           << ",\"r04\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x04))])
           << ",\"r09\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x09))])
           << ",\"r1d\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x1D))])
           << ",\"r1e\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x1E))])
           << ",\"r1f\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x1F))])
           << ",\"r35\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x35))])
           << ",\"r36\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x36))])
           << ",\"r37\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x37))])
           << ",\"r38\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x38))])
           << ",\"r66\":" << static_cast<unsigned>(bus.hwmRegs_[std::make_pair(bank, std::uint8_t(0x66))]) << "}";
        return os.str();
    }
    if (op == "f2.vclamp2_disable" && tok.size() >= 4u) {
        const std::uint8_t base = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t init9b = static_cast<std::uint8_t>(parseU64(tok[3]));
        MockEcTransport ec;
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x9B))] = init9b;
        s02a::VClampDynamicConfig cfg;
        cfg.isArlVClamp3 = false;
        cfg.bank1Base = base;
        cfg.enableDynamic = false;
        const s02a::S02aStatus st = s02a::applyVClampDynamic(ec, cfg, s02a::S02aExecMode::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << st.error
           << ",\"final_9b\":" << static_cast<unsigned>(ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x9B))])
           << ",\"ec\":";
        appendEcLogJson(os, ec.log_, true);
        os << "}";
        return os.str();
    }
    if (op == "f2.vclamp3_ops" && tok.size() >= 4u) {
        const std::uint8_t init89 = static_cast<std::uint8_t>(parseU64(tok[2]));
        const int doDisable = static_cast<int>(parseI64(tok[3]));
        MockEcTransport ec;
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x89))] = init89;
        if (doDisable) {
            s02a::VClampDynamicConfig cfg;
            cfg.isArlVClamp3 = true;
            cfg.enableDynamic = false;
            (void)s02a::applyVClampDynamic(ec, cfg, s02a::S02aExecMode::SafeHardwareWrite);
        }
        s02a::VClampDynamicConfig out;
        (void)s02a::readVClampDynamic(ec, true, 0u, out);
        os << "\"ok\":true,\"final_89\":" << static_cast<unsigned>(ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x89))])
           << ",\"is_dyn\":" << (out.enableDynamic ? 1 : 0) << "}";
        return os.str();
    }
    if (op == "f2.vlatch_read" && tok.size() >= 6u) {
        MockEcTransport ec;
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x65))] = static_cast<std::uint8_t>(parseU64(tok[2]));
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x66))] = static_cast<std::uint8_t>(parseU64(tok[3]));
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x67))] = static_cast<std::uint8_t>(parseU64(tok[4]));
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x68))] = static_cast<std::uint8_t>(parseU64(tok[5]));
        double vmin = 0.0, vmax = 0.0;
        std::uint32_t pk = 0u;
        const s02a::S02aStatus st = s02a::readVLatch(ec, s02a::S02aExecMode::SafeHardwareWrite, vmin, vmax, pk);
        os << "\"ok\":true,\"err\":" << st.error
           << ",\"vmin\":" << fmtDouble(vmin)
           << ",\"vmax\":" << fmtDouble(vmax)
           << ",\"pk\":" << pk << "}";
        return os.str();
    }

    // ------------------------------------------------------------------------
    // FAMILY 3: SIO_SMB / SIO_SB_RMI / SIO_PECI / rd_ec_ll_comet / USBOSC2
    // ------------------------------------------------------------------------
    if (op == "f3.sio_smb_wr_byte" && tok.size() >= 6u) {
        const std::uint16_t base = static_cast<std::uint16_t>(parseU64(tok[2]));
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[3]));
        const std::uint8_t reg = static_cast<std::uint8_t>(parseU64(tok[4]));
        const std::uint8_t val = static_cast<std::uint8_t>(parseU64(tok[5]));
        MockLowLevelBus bus;
        bus.sioSmbEnabled_ = true;
        bus.sioSmbBase_ = base;
        bus.ioPorts_[0x2Fu] = 0u;
        R84SioLowLevelTransport sio(bus, R84S02bMode::SafeHardwareWrite);
        // Set smbBase via initialize() reading CR 0x62/0x63
        // Note: R84SioLowLevelTransport default smbBase_ is 0x0B00; initialize reads 0x2F.
        // We seed base=0x0B00 directly for lockstep or match default 0x0B00.
        const int rc = sio.writeSioSmbByte(addr, reg, val);
        os << "\"ok\":true,\"err\":" << rc << ",\"base\":" << sio.smbBase() << ",\"io\":";
        appendIoLogJson(os, bus.ioLog_, sio.smbBase());
        os << "}";
        return os.str();
    }
    if (op == "f3.sio_smb_rd_word" && tok.size() >= 6u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t reg = static_cast<std::uint8_t>(parseU64(tok[3]));
        const std::uint8_t lo = static_cast<std::uint8_t>(parseU64(tok[4]));
        const std::uint8_t hi = static_cast<std::uint8_t>(parseU64(tok[5]));
        MockLowLevelBus bus;
        bus.sioSmbEnabled_ = true;
        bus.sioSmbBase_ = 0x0B00u;
        bus.sioSmbData0_ = lo;
        bus.sioSmbData1_ = hi;
        R84SioLowLevelTransport sio(bus, R84S02bMode::SafeHardwareWrite);
        std::uint16_t out = 0u;
        const int rc = sio.readSioSmbWord(addr, reg, out);
        os << "\"ok\":true,\"err\":" << rc << ",\"val\":" << out << ",\"io\":";
        appendIoLogJson(os, bus.ioLog_, sio.smbBase());
        os << "}";
        return os.str();
    }
    if (op == "f3.sio_smb_wr_word" && tok.size() >= 6u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t reg = static_cast<std::uint8_t>(parseU64(tok[3]));
        const std::uint16_t val = static_cast<std::uint16_t>(parseU64(tok[4]));
        const int replay = static_cast<int>(parseI64(tok[5]));
        MockLowLevelBus bus;
        bus.sioSmbEnabled_ = true;
        bus.sioSmbBase_ = 0x0B00u;
        R84SioLowLevelTransport sio(bus, replay ? R84S02bMode::FaithfulElfReplay : R84S02bMode::SafeHardwareWrite);
        const int rc = sio.writeSioSmbWord(addr, reg, val);
        os << "\"ok\":true,\"err\":" << rc << ",\"io\":";
        appendIoLogJson(os, bus.ioLog_, sio.smbBase());
        os << "}";
        return os.str();
    }
    if (op == "f3.sio_sb_rmi_mb" && tok.size() >= 14u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t cmd = static_cast<std::uint8_t>(parseU64(tok[3]));
        const std::array<std::uint8_t, 4> din = {{
            static_cast<std::uint8_t>(parseU64(tok[4])),
            static_cast<std::uint8_t>(parseU64(tok[5])),
            static_cast<std::uint8_t>(parseU64(tok[6])),
            static_cast<std::uint8_t>(parseU64(tok[7]))
        }};
        const std::uint8_t st37 = static_cast<std::uint8_t>(parseU64(tok[8]));
        const std::uint8_t o0 = static_cast<std::uint8_t>(parseU64(tok[9]));
        const std::uint8_t o1 = static_cast<std::uint8_t>(parseU64(tok[10]));
        const std::uint8_t o2 = static_cast<std::uint8_t>(parseU64(tok[11]));
        const std::uint8_t o3 = static_cast<std::uint8_t>(parseU64(tok[12]));
        const int replay = static_cast<int>(parseI64(tok[13]));
        MockLowLevelBus bus;
        bus.sioSmbEnabled_ = true;
        bus.sbrmiMode_ = true;
        bus.sioSmbBase_ = 0x0B20u;
        bus.sbrmiRegs_[0x02u] = 0x02u;
        bus.sbrmiRegs_[0x37u] = st37;
        bus.sbrmiRegs_[0x31u] = o0;
        bus.sbrmiRegs_[0x32u] = o1;
        bus.sbrmiRegs_[0x33u] = o2;
        bus.sbrmiRegs_[0x34u] = o3;
        MockSioTransport sio;
        R84SioSbRmiTransport sbrmi(bus, sio);
        const R84SbRmiReply rep = sbrmi.mailboxCmd(
            addr, cmd, din, replay ? R84S02bMode::FaithfulElfReplay : R84S02bMode::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << rep.error
           << ",\"status\":" << static_cast<unsigned>(rep.statusCode)
           << ",\"payload\":\"" << toHexBytes(rep.payload.data(), rep.payload.size()) << "\""
           << ",\"ops\":[";
        for (std::size_t i = 0; i < bus.sbrmiLog_.size(); ++i) {
            if (i) os << ",";
            os << "[\"" << bus.sbrmiLog_[i].op << "\"," << static_cast<unsigned>(bus.sbrmiLog_[i].reg)
               << "," << static_cast<unsigned>(bus.sbrmiLog_[i].val) << "]";
        }
        os << "]}";
        return os.str();
    }
    if (op == "f3.sio_peci_stop_ec") {
        MockSioTransport sio;
        MockEcTransport ec;
        MockClock clk;
        R84SioPeciTransport peci(sio, &ec, clk);
        const int rc = peci.stopEcPeci();
        os << "\"ok\":true,\"err\":" << rc << ",\"ec\":";
        appendEcLogJson(os, ec.log_, true);
        os << "}";
        return os.str();
    }
    if (op == "f3.sio_peci_custom_read" && tok.size() >= 8u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t cmd = static_cast<std::uint8_t>(parseU64(tok[3]));
        const std::uint8_t rdLen = static_cast<std::uint8_t>(parseU64(tok[4]));
        const std::uint8_t cc = static_cast<std::uint8_t>(parseU64(tok[5]));
        const std::vector<std::uint8_t> wrData = fromHexBytes(tok[6]);
        const std::vector<std::uint8_t> rd8 = fromHexBytes(tok[7]);
        MockSioTransport sio;
        MockEcTransport ec;
        MockClock clk;
        sio.hwm_[std::make_pair(std::uint8_t(7), std::uint8_t(0x2A))] = cc;
        for (std::size_t i = 0; i < 8u && i < rd8.size(); ++i) {
            sio.hwm_[std::make_pair(std::uint8_t(7), static_cast<std::uint8_t>(0x2Bu + i))] = rd8[i];
        }
        R84SioPeciTransport peci(sio, &ec, clk);
        const R84PeciReply rep = peci.customRead(addr, cmd, wrData, rdLen);
        os << "\"ok\":true,\"err\":" << rep.error
           << ",\"cc\":" << static_cast<unsigned>(rep.completionCode)
           << ",\"eax\":" << rep.eax << ",\"edx\":" << rep.edx
           << ",\"reg0b\":" << static_cast<unsigned>(sio.hwm_[std::make_pair(std::uint8_t(7), std::uint8_t(0x0B))])
           << ",\"hwm_w\":";
        appendEcLogJson(os, sio.hwmLog_, true);
        os << "}";
        return os.str();
    }
    if (op == "f3.sio_peci_get_temp" && tok.size() >= 5u) {
        const std::uint8_t tjMax = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t lo31 = static_cast<std::uint8_t>(parseU64(tok[3]));
        const std::uint8_t hi32 = static_cast<std::uint8_t>(parseU64(tok[4]));
        MockSioTransport sio;
        MockEcTransport ec;
        MockClock clk;
        sio.hwm_[std::make_pair(std::uint8_t(7), std::uint8_t(0x09))] = tjMax;
        sio.hwm_[std::make_pair(std::uint8_t(7), std::uint8_t(0x31))] = lo31;
        sio.hwm_[std::make_pair(std::uint8_t(7), std::uint8_t(0x32))] = hi32;
        R84SioPeciTransport peci(sio, &ec, clk);
        int tempC = 0;
        const int rc = peci.getTempC(0x30u, tempC);
        os << "\"ok\":true,\"err\":" << rc << ",\"temp\":" << tempC << "}";
        return os.str();
    }
    if (op == "f3.rd_ec_ll_comet" && tok.size() >= 4u) {
        const int vtype = static_cast<int>(parseI64(tok[2]));
        const std::uint8_t f1 = static_cast<std::uint8_t>(parseU64(tok[3]));
        const double mohmS02b = r84ReadEcLlCometi(vtype, f1, 0);
        MockEcTransport ec;
        ec.ram_[std::make_pair(std::uint8_t(0), std::uint8_t(0xF1))] = f1;
        const R84EcLoadlineReading llS08 = r84ReadEcLoadlineComet(vtype, &ec, 0);
        os << "\"ok\":true,\"s02b_mohm\":" << fmtDouble(mohmS02b)
           << ",\"s08_level\":" << llS08.level
           << ",\"s08_mohm\":" << fmtDouble(llS08.mohm) << "}";
        return os.str();
    }
    if (op == "f3.usbosc2_prescaler" && tok.size() >= 3u) {
        const double rate = parseDouble(tok[2]);
        const std::uint32_t presc = R84UsbOscController::prescalerForSampleRate(rate);
        const std::array<std::uint8_t, 7> pkt = R84UsbOscController::buildPrescalerPacket(rate);
        os << "\"ok\":true,\"prescaler\":" << presc
           << ",\"pkt\":\"" << toHexBytes(pkt.data(), pkt.size()) << "\"}";
        return os.str();
    }

    // ------------------------------------------------------------------------
    // FAMILY 4: AMD FCH BCLK (0/1/2) + PState + amdvf + Strix Halo TDC/THM SMU
    // ------------------------------------------------------------------------
    if (op == "f4.fch_bclk_get0" && tok.size() >= 3u) {
        const std::uint32_t reg10 = static_cast<std::uint32_t>(parseU64(tok[2]));
        MockLowLevelBus bus;
        bus.mmio_[UINT64_C(0xFED80E10)] = reg10;
        double mhz = 0.0;
        const int rc = readFchBclk(0, bus, nullptr, R84S03Mode::SafeHardwareWrite, mhz);
        os << "\"ok\":true,\"err\":" << rc << ",\"mhz\":" << fmtDouble(mhz) << "}";
        return os.str();
    }
    if (op == "f4.fch_bclk_set0" && tok.size() >= 6u) {
        const double target = parseDouble(tok[2]);
        MockLowLevelBus bus;
        bus.mmio_[UINT64_C(0xFED80E08)] = parseU64(tok[3]);
        bus.mmio_[UINT64_C(0xFED80E40)] = parseU64(tok[4]);
        bus.mmio_[UINT64_C(0xFED80E10)] = parseU64(tok[5]);
        const CpuFunctionsStatus st = applyFchBclk(0, target, 100.0, bus, nullptr, nullptr, R84S03Mode::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << st.error << ",\"mmio_w\":";
        appendMmioWritesJson(os, bus.mmioLog_);
        os << "}";
        return os.str();
    }
    if (op == "f4.fch_bclk_get1" && tok.size() >= 7u) {
        MockLowLevelBus bus;
        MockSmbusTransport smb;
        smb.bytes_[std::make_pair(std::uint8_t(0xD2), std::uint8_t(0xE7))] = static_cast<std::uint8_t>(parseU64(tok[2]));
        smb.bytes_[std::make_pair(std::uint8_t(0xD2), std::uint8_t(0xE6))] = static_cast<std::uint8_t>(parseU64(tok[3]));
        smb.bytes_[std::make_pair(std::uint8_t(0xD2), std::uint8_t(0xE5))] = static_cast<std::uint8_t>(parseU64(tok[4]));
        smb.bytes_[std::make_pair(std::uint8_t(0xD2), std::uint8_t(0xE4))] = static_cast<std::uint8_t>(parseU64(tok[5]));
        smb.bytes_[std::make_pair(std::uint8_t(0xD2), std::uint8_t(0xE0))] = static_cast<std::uint8_t>(parseU64(tok[6]));
        double mhz = 0.0;
        const int rc = readFchBclk(1, bus, &smb, R84S03Mode::SafeHardwareWrite, mhz);
        os << "\"ok\":true,\"err\":" << rc << ",\"mhz\":" << fmtDouble(mhz) << "}";
        return os.str();
    }
    if (op == "f4.fch_bclk_set1" && tok.size() >= 3u) {
        const double target = parseDouble(tok[2]);
        MockLowLevelBus bus;
        MockSmbusTransport smb;
        const CpuFunctionsStatus st = applyFchBclk(1, target, 100.0, bus, nullptr, &smb, R84S03Mode::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << st.error << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f4.ec_clkgen_rd" && tok.size() >= 4u) {
        MockEcTransport ec;
        ec.ram_[std::make_pair(std::uint8_t(2), std::uint8_t(0xC3))] = static_cast<std::uint8_t>(parseU64(tok[2]));
        ec.ram_[std::make_pair(std::uint8_t(2), std::uint8_t(0xC4))] = static_cast<std::uint8_t>(parseU64(tok[3]));
        int n = 0;
        const int rc = readEcClkgenN(ec, n);
        os << "\"ok\":true,\"err\":" << rc << ",\"n\":" << n << "}";
        return os.str();
    }
    if (op == "f4.ec_clkgen_wr" && tok.size() >= 4u) {
        MockEcTransport ec;
        ec.ram_[std::make_pair(std::uint8_t(2), std::uint8_t(0xC3))] = static_cast<std::uint8_t>(parseU64(tok[2]));
        const int n = static_cast<int>(parseI64(tok[3]));
        const int rc = writeEcClkgenN(ec, n, R84S03Mode::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << rc << ",\"ec\":";
        appendEcLogJson(os, ec.log_, true);
        os << "}";
        return os.str();
    }
    if (op == "f4.fch_bclk_get2" && tok.size() >= 4u) {
        MockLowLevelBus bus;
        MockSmbusTransport smb;
        smb.blocks_[std::make_pair(std::uint8_t(0xD2), std::uint8_t(0x10))] = {
            static_cast<std::uint8_t>(parseU64(tok[2])),
            static_cast<std::uint8_t>(parseU64(tok[3]))
        };
        double mhz = 0.0;
        const int rc = readFchBclk(2, bus, &smb, R84S03Mode::SafeHardwareWrite, mhz);
        os << "\"ok\":true,\"err\":" << rc << ",\"mhz\":" << fmtDouble(mhz) << "}";
        return os.str();
    }
    if (op == "f4.amd_msr_c0010293" && tok.size() >= 3u) {
        const std::uint64_t raw = parseU64(tok[2]);
        AmdVfCoreSample sample;
        const int rc = decodeAmdMsrC0010293(raw, sample);
        os << "\"ok\":true,\"err\":" << rc
           << ",\"freq\":" << sample.freqMhz
           << ",\"vid\":" << sample.vidMv << "}";
        return os.str();
    }
    if (op == "f4.amd_co_percore" && tok.size() >= 5u) {
        const int ccd = static_cast<int>(parseI64(tok[2]));
        const int core = static_cast<int>(parseI64(tok[3]));
        const int val = static_cast<int>(parseI64(tok[4]));
        const std::uint32_t packed = packGptPerCoreCurveOptArg(ccd, core, val);
        os << "\"ok\":true,\"packed\":" << packed << "}";
        return os.str();
    }
    if (op == "f4.amd_pstate" && tok.size() >= 10u) {
        R8AmdPlatformContext ctx;
        ctx.logicalCpus = 1u;
        const bool zen5 = (parseI64(tok[2]) != 0);
        ctx.isGranite = zen5;
        ctx.isShimada = false;
        ctx.isGpt = false;
        AmdPStateConfig cfg;
        cfg.pstateIndex = static_cast<unsigned>(parseU64(tok[3]));
        cfg.enable = (parseI64(tok[4]) != 0);
        cfg.fid = static_cast<std::uint16_t>(parseU64(tok[5]));
        cfg.did = static_cast<std::uint8_t>(parseU64(tok[6]));
        cfg.vid = static_cast<std::uint8_t>(parseU64(tok[7]));
        cfg.cpbEnable = (parseI64(tok[8]) != 0);
        cfg.targetFreqMhz = static_cast<std::uint32_t>(parseU64(tok[9]));
        MockLowLevelBus bus;
        bus.msr_[0xC0010015u] = (tok.size() >= 11u) ? parseU64(tok[10]) : 0ULL;
        if (tok.size() >= 12u) {
            bus.msr_[0xC0010064u + cfg.pstateIndex] = parseU64(tok[11]);
        }
        const CpuFunctionsStatus st = applyAmdPState(ctx, cfg, bus);
        os << "\"ok\":true,\"err\":" << st.error << ",\"msr_w\":";
        appendMsrWritesJson(os, bus.msrLog_);
        os << "}";
        return os.str();
    }
    if (op == "f4.strix_limits" && tok.size() >= 14u) {
        R8AmdPlatformContext ctx;
        ctx.isStrixHalo = (parseI64(tok[2]) != 0);
        ctx.isGpt = (parseI64(tok[3]) != 0);
        ctx.isPhoenix = (parseI64(tok[4]) != 0);
        ctx.isRaphael = (parseI64(tok[5]) != 0);
        ctx.isGranite = false;
        PerCcxOcLimitsRequest req;
        req.hasPpt = (parseI64(tok[6]) != 0);
        req.pptW = static_cast<std::uint32_t>(parseU64(tok[7]));
        req.hasTdc = (parseI64(tok[8]) != 0);
        req.tdcA = static_cast<std::uint32_t>(parseU64(tok[9]));
        req.hasEdc = (parseI64(tok[10]) != 0);
        req.edcA = static_cast<std::uint32_t>(parseU64(tok[11]));
        req.hasThm = (parseI64(tok[12]) != 0);
        req.thmC = static_cast<std::uint32_t>(parseU64(tok[13]));
        MockAmdSmuTransport smu;
        const CpuFunctionsStatus st = applyPerCcxOcLimits(ctx, req, smu);
        os << "\"ok\":true,\"err\":" << st.error << ",\"smu\":[";
        for (std::size_t i = 0; i < smu.log_.size(); ++i) {
            if (i) os << ",";
            os << "[\"" << smu.log_[i].kind << "\"," << smu.log_[i].cmd << "," << smu.log_[i].arg << "]";
        }
        os << "]}";
        return os.str();
    }

    // ------------------------------------------------------------------------
    // FAMILY 5: Intel OCMB Codecs (wrRatio, MaxVLimit, percoreoverride, VF, TRL)
    // ------------------------------------------------------------------------
    if (op == "f5.wrratio" && tok.size() >= 7u) {
        const bool isNvl = (parseI64(tok[2]) != 0);
        const unsigned coreIdx = static_cast<unsigned>(parseU64(tok[3]));
        const std::uint32_t physId = static_cast<std::uint32_t>(parseU64(tok[4]));
        const std::uint32_t initEax = static_cast<std::uint32_t>(parseU64(tok[5]));
        const std::uint8_t ratio = static_cast<std::uint8_t>(parseU64(tok[6]));
        MockLowLevelBus bus;
        bus.preserveMsrOnWrite_ = true;
        bus.msr_[0x150u] = initEax;
        r84_s04a::R8CoreTopology topo;
        topo.physIds.assign(coreIdx + 1u, 0u);
        topo.physIds[coreIdx] = physId;
        const int rc = r84_s04a::wrRatio(bus, topo, coreIdx, ratio, isNvl);
        os << "\"ok\":true,\"err\":" << rc << ",\"msr_w\":";
        appendMsrWritesJson(os, bus.msrLog_);
        os << "}";
        return os.str();
    }
    if (op == "f5.rd_fused_pcratio" && tok.size() >= 6u) {
        const bool isNvl = (parseI64(tok[2]) != 0);
        const unsigned coreIdx = static_cast<unsigned>(parseU64(tok[3]));
        const std::uint32_t physId = static_cast<std::uint32_t>(parseU64(tok[4]));
        const std::uint32_t initEax = static_cast<std::uint32_t>(parseU64(tok[5]));
        MockLowLevelBus bus;
        bus.preserveMsrOnWrite_ = true;
        bus.msr_[0x150u] = initEax;
        r84_s04a::R8CoreTopology topo;
        topo.physIds.assign(coreIdx + 1u, 0u);
        topo.physIds[coreIdx] = physId;
        std::uint8_t outRatio = 0u;
        const int rc = r84_s04a::rdFusedPcRatio(bus, topo, coreIdx, isNvl, outRatio);
        os << "\"ok\":true,\"err\":" << rc << ",\"ratio\":" << static_cast<unsigned>(outRatio) << ",\"msr_w\":";
        appendMsrWritesJson(os, bus.msrLog_);
        os << "}";
        return os.str();
    }
    if (op == "f5.max_vlimit_7dom" && tok.size() >= 10u) {
        const std::uint32_t initEax = static_cast<std::uint32_t>(parseU64(tok[2]));
        std::array<std::uint32_t, 7> vlims = {{
            static_cast<std::uint32_t>(parseU64(tok[3])),
            static_cast<std::uint32_t>(parseU64(tok[4])),
            static_cast<std::uint32_t>(parseU64(tok[5])),
            static_cast<std::uint32_t>(parseU64(tok[6])),
            static_cast<std::uint32_t>(parseU64(tok[7])),
            static_cast<std::uint32_t>(parseU64(tok[8])),
            static_cast<std::uint32_t>(parseU64(tok[9]))
        }};
        MockLowLevelBus bus;
        bus.preserveMsrOnWrite_ = true;
        bus.msr_[0x150u] = initEax;
        r84_s04a::R8CoreTopology topo;
        topo.physicalCores = 1u;
        r84_s04a::IntelCtl3Controller ctl3(topo);
        const r84_s04a::S04aStatus st = ctl3.onApplyVLimits(bus, vlims);
        os << "\"ok\":true,\"err\":" << st.error << ",\"msr_w\":";
        appendMsrWritesJson(os, bus.msrLog_);
        os << "}";
        return os.str();
    }
    if (op == "f5.ocmb_vid" && tok.size() >= 4u) {
        const int mv = static_cast<int>(parseI64(tok[2]));
        const std::uint32_t rawVid = static_cast<std::uint32_t>(parseU64(tok[3]));
        const std::uint32_t enc = r84_s04b::encodeOcmbVid(mv);
        const int dec = r84_s04b::decodeOcmbVid(rawVid);
        os << "\"ok\":true,\"enc\":" << enc << ",\"dec\":" << dec << "}";
        return os.str();
    }
    if (op == "f5.percore_override" && tok.size() >= 4u) {
        const bool enable = (parseI64(tok[2]) != 0);
        const std::uint32_t initEax = static_cast<std::uint32_t>(parseU64(tok[3]));
        MockLowLevelBus bus;
        bus.preserveMsrOnWrite_ = true;
        bus.msr_[0x150u] = initEax;
        const int rc = s05SetPerCoreOverride(bus, enable);
        os << "\"ok\":true,\"err\":" << rc << ",\"msr_w\":";
        appendMsrWritesJson(os, bus.msrLog_);
        os << "}";
        return os.str();
    }
    if (op == "f5.vf_codec" && tok.size() >= 5u) {
        const int mv = static_cast<int>(parseI64(tok[2]));
        const std::uint32_t rawLo = static_cast<std::uint32_t>(parseU64(tok[3]));
        const int vIdx = static_cast<int>(parseI64(tok[4]));
        VfCodecVariant var = VfCodecVariant::SafeExact;
        if (vIdx == 1) var = VfCodecVariant::ElfLegacyCoreTrunc;
        else if (vIdx == 2) var = VfCodecVariant::ElfRoundingWithSub1;
        else if (vIdx == 3) var = VfCodecVariant::ElfRoundingWithCallerP1;
        std::uint32_t encLo = 0u;
        const int encRc = s05EncodeVfOffsetLo32(mv, var, encLo);
        const int decMv = s05DecodeVfOffsetMv(rawLo, var);
        os << "\"ok\":true,\"enc_err\":" << encRc << ",\"enc_lo\":" << encLo << ",\"dec_mv\":" << decMv << "}";
        return os.str();
    }
    if (op == "f5.vf_write_ocmb" && tok.size() >= 10u) {
        const int genIdx = static_cast<int>(parseI64(tok[2]));
        const int domain = static_cast<int>(parseI64(tok[3]));
        const int coreOrTile = static_cast<int>(parseI64(tok[4]));
        const bool perCore = (parseI64(tok[5]) != 0);
        const int row = static_cast<int>(parseI64(tok[6]));
        const int mv = static_cast<int>(parseI64(tok[7]));
        const std::uint32_t physId = static_cast<std::uint32_t>(parseU64(tok[8]));
        const int replay = static_cast<int>(parseI64(tok[9]));
        const bool ringLegacy = (tok.size() >= 11u) && (parseI64(tok[10]) != 0);
        S05IntelGen gen = S05IntelGen::AdlRplRkl;
        if (genIdx == 0) gen = S05IntelGen::LegacyCml;
        else if (genIdx == 2) gen = S05IntelGen::ArrowLake;
        else if (genIdx == 3) gen = S05IntelGen::NovaLake;
        MockLowLevelBus bus;
        bus.preserveMsrOnWrite_ = true;
        bus.msr_[0x150u] = 0ULL;
        const S05ExecutionMode mode = replay ? S05ExecutionMode::FaithfulElfReplay : S05ExecutionMode::SafeHardwareWrite;
        int rc = 0;
        if (ringLegacy) {
            rc = s05WriteVfPointOffsetRingLegacy(bus, gen, row, mv, physId, mode);
        } else {
            std::vector<std::uint32_t> cids(static_cast<std::size_t>(coreOrTile + 1), 0u);
            cids[static_cast<std::size_t>(coreOrTile)] = physId;
            rc = s05WriteVfPointOffset(bus, gen, domain, coreOrTile, perCore, row, mv, cids, mode);
        }
        os << "\"ok\":true,\"err\":" << rc << ",\"msr_w\":";
        appendMsrWritesJson(os, bus.msrLog_);
        os << "}";
        return os.str();
    }
    if (op == "f5.set_oc_trl" && tok.size() >= 20u) {
        const bool isEcore = (parseI64(tok[2]) != 0);
        const int cu = static_cast<int>(parseI64(tok[3]));
        std::vector<int> ratios(8u, 0), counts(8u, 0);
        for (std::size_t i = 0; i < 8u; ++i) ratios[i] = static_cast<int>(parseI64(tok[4u + i]));
        for (std::size_t i = 0; i < 8u; ++i) counts[i] = static_cast<int>(parseI64(tok[12u + i]));
        MockLowLevelBus bus;
        bus.preserveMsrOnWrite_ = true;
        bus.msr_[0x150u] = 0ULL;
        const int rc = s05SetNvlOcTurboRatioLimits(bus, isEcore, cu, ratios, counts);
        os << "\"ok\":true,\"err\":" << rc << ",\"msr_w\":";
        appendMsrWritesJson(os, bus.msrLog_);
        os << "}";
        return os.str();
    }

    // ------------------------------------------------------------------------
    // FAMILY 6: DDR5 RCDRW + PMIC + EC_PMIC2
    // ------------------------------------------------------------------------
    if (op == "f6.rcd_read" && tok.size() >= 11u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t ch = static_cast<std::uint8_t>(parseU64(tok[3]));
        const std::uint8_t page = static_cast<std::uint8_t>(parseU64(tok[4]));
        const std::uint8_t reg = static_cast<std::uint8_t>(parseU64(tok[5]));
        MockSmbusTransport smb;
        for (std::size_t i = 0; i < 5u; ++i) {
            smb.readQueue_.push_back(static_cast<std::uint8_t>(parseU64(tok[6u + i])));
        }
        std::array<std::uint8_t, 4> out{{}};
        const int rc = readRcdDword(smb, addr, ch, page, reg, out);
        os << "\"ok\":true,\"err\":" << rc
           << ",\"out\":[" << static_cast<unsigned>(out[0]) << "," << static_cast<unsigned>(out[1])
           << "," << static_cast<unsigned>(out[2]) << "," << static_cast<unsigned>(out[3]) << "]"
           << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f6.rcd_write" && tok.size() >= 12u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t ch = static_cast<std::uint8_t>(parseU64(tok[3]));
        const std::uint8_t page = static_cast<std::uint8_t>(parseU64(tok[4]));
        const std::uint8_t reg = static_cast<std::uint8_t>(parseU64(tok[5]));
        const std::size_t len = static_cast<std::size_t>(parseU64(tok[6]));
        const std::uint8_t data[4] = {
            static_cast<std::uint8_t>(parseU64(tok[7])),
            static_cast<std::uint8_t>(parseU64(tok[8])),
            static_cast<std::uint8_t>(parseU64(tok[9])),
            static_cast<std::uint8_t>(parseU64(tok[10]))
        };
        const int replay = static_cast<int>(parseI64(tok[11]));
        MockSmbusTransport smb;
        const int rc = writeRcdDword(
            smb, addr, ch, page, reg, len ? data : nullptr, len,
            replay ? S06ExecutionPolicy::FaithfulElfReplay : S06ExecutionPolicy::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << rc << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f6.pmic_sum_current" && tok.size() >= 7u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t r1a = static_cast<std::uint8_t>(parseU64(tok[3]));
        const std::uint8_t r1b = static_cast<std::uint8_t>(parseU64(tok[4]));
        const bool enable = (parseI64(tok[5]) != 0);
        const int replay = static_cast<int>(parseI64(tok[6]));
        MockSmbusTransport smb;
        smb.bytes_[std::make_pair(addr, std::uint8_t(0x1A))] = r1a;
        smb.bytes_[std::make_pair(addr, std::uint8_t(0x1B))] = r1b;
        const int rc = setPmicSumCurrent(
            smb, addr, enable,
            replay ? S06ExecutionPolicy::FaithfulElfReplay : S06ExecutionPolicy::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << rc
           << ",\"final_1a\":" << static_cast<unsigned>(smb.bytes_[std::make_pair(addr, std::uint8_t(0x1A))])
           << ",\"final_1b\":" << static_cast<unsigned>(smb.bytes_[std::make_pair(addr, std::uint8_t(0x1B))])
           << ",\"smb\":";
        appendSmbLogJson(os, smb.log_);
        os << "}";
        return os.str();
    }
    if (op == "f6.pmic_vendor" && tok.size() >= 4u) {
        const std::uint8_t r3c = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t r3d = static_cast<std::uint8_t>(parseU64(tok[3]));
        const PmicVendor v = decodePmicVendor(r3c, r3d);
        os << "\"ok\":true,\"vendor\":" << static_cast<unsigned>(v) << "}";
        return os.str();
    }
    if (op == "f6.pmic_anpec_reso" && tok.size() >= 6u) {
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(tok[2]));
        const std::uint8_t r2b = static_cast<std::uint8_t>(parseU64(tok[3]));
        const bool highV = (parseI64(tok[4]) != 0);
        const int replay = static_cast<int>(parseI64(tok[5]));
        MockSmbusTransport smb;
        smb.bytes_[std::make_pair(addr, std::uint8_t(0x2B))] = r2b;
        const int rc = switchPmicAnpecResolution(
            smb, addr, highV,
            replay ? S06ExecutionPolicy::FaithfulElfReplay : S06ExecutionPolicy::SafeHardwareWrite);
        os << "\"ok\":true,\"err\":" << rc
           << ",\"final_2b\":" << static_cast<unsigned>(smb.bytes_[std::make_pair(addr, std::uint8_t(0x2B))]) << "}";
        return os.str();
    }
    if (op == "f6.ec_pmic2_apply" && tok.size() >= 19u) {
        MockEcTransport ec;
        MockLowLevelBus bus;
        EcPmic2ApplyRequest req;
        req.slot = static_cast<std::uint8_t>(parseU64(tok[2]));
        req.highVMode = (parseI64(tok[3]) != 0);
        req.swaMv = static_cast<unsigned>(parseU64(tok[4]));
        req.swbMv = static_cast<unsigned>(parseU64(tok[5]));
        req.swcMv = static_cast<unsigned>(parseU64(tok[6]));
        req.v18Mv = static_cast<unsigned>(parseU64(tok[7]));
        req.v10Mv = static_cast<unsigned>(parseU64(tok[8]));
        req.fswAKhz = static_cast<unsigned>(parseU64(tok[9]));
        req.fswBKhz = static_cast<unsigned>(parseU64(tok[10]));
        req.fswCKhz = static_cast<unsigned>(parseU64(tok[11]));
        req.ocpA = parseDouble(tok[12]);
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x73))] = static_cast<std::uint8_t>(parseU64(tok[13]));
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x74))] = static_cast<std::uint8_t>(parseU64(tok[14]));
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x75))] = static_cast<std::uint8_t>(parseU64(tok[15]));
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x76))] = static_cast<std::uint8_t>(parseU64(tok[16]));
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x77))] = static_cast<std::uint8_t>(parseU64(tok[17]));
        ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x78))] = static_cast<std::uint8_t>(parseU64(tok[18]));
        EcPmic2ApplyReport rep;
        const int rc = applyEcPmic2(ec, bus, req, S06ExecutionPolicy::SafeHardwareWrite, &rep);
        os << "\"ok\":true,\"err\":" << rc
           << ",\"r72\":" << static_cast<unsigned>(ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x72))])
           << ",\"r73\":" << static_cast<unsigned>(ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x73))])
           << ",\"r74\":" << static_cast<unsigned>(ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x74))])
           << ",\"r75\":" << static_cast<unsigned>(ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x75))])
           << ",\"r76\":" << static_cast<unsigned>(ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x76))])
           << ",\"r77\":" << static_cast<unsigned>(ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x77))])
           << ",\"r78\":" << static_cast<unsigned>(ec.ram_[std::make_pair(std::uint8_t(1), std::uint8_t(0x78))]) << "}";
        return os.str();
    }

    // ------------------------------------------------------------------------
    // FAMILY 7: eff_cal (10 benchmarks) + target_diesense + warmthColor
    // ------------------------------------------------------------------------
    if (op == "f7.eff_cal" && tok.size() >= 6u) {
        const int bIdx = static_cast<int>(parseI64(tok[2]));
        const unsigned cores = static_cast<unsigned>(parseU64(tok[3]));
        const unsigned freq = static_cast<unsigned>(parseU64(tok[4]));
        const double val = parseDouble(tok[5]);
        R84EffInputs in;
        in.benchmark = static_cast<R84EffBenchmark>(bIdx);
        in.vendor = R84EffVendor::Intel;
        in.cores = cores;
        in.freqMhz = freq;
        in.hasCoresField = true;
        in.hasFreqField = true;
        if (r84EffIsTimeBased(in.benchmark)) {
            in.minutes = 0.0;
            in.seconds = val;
            in.hasMinutesField = true;
            in.hasSecondsField = true;
        } else {
            in.score = val;
            in.hasScoreField = true;
        }
        R84EffEvaluator ev(R84S08S09Policy::SafeHardwareWrite);
        const R84EffResult res = ev.evaluate(in);
        os << "\"ok\":true,\"computed\":" << (res.computed ? 1 : 0)
           << ",\"eff\":" << fmtDouble(res.efficiency)
           << ",\"eff_bits\":" << doubleBits(res.efficiency) << "}";
        return os.str();
    }
    if (op == "f7.diesense_load_current" && tok.size() >= 9u) {
        const int useDefault = static_cast<int>(parseI64(tok[2]));
        std::vector<double> feats;
        for (std::size_t i = 0; i < 6u; ++i) feats.push_back(parseDouble(tok[3u + i]));
        std::vector<double> weights;
        if (!useDefault) {
            for (std::size_t i = 9u; i < tok.size(); ++i) weights.push_back(parseDouble(tok[i]));
        }
        const double cur = s05ComputeDieSenseLoadCurrentA(feats, weights);
        os << "\"ok\":true,\"current\":" << fmtDouble(cur)
           << ",\"bits\":" << doubleBits(cur) << "}";
        return os.str();
    }
    if (op == "f7.diesense_cooler" && tok.size() >= 8u) {
        const double powerW = parseDouble(tok[2]);
        std::vector<double> feats;
        for (std::size_t i = 0; i < 5u; ++i) feats.push_back(parseDouble(tok[3u + i]));
        const double score = s05ComputeDieSenseCoolerScore(feats, powerW);
        os << "\"ok\":true,\"score\":" << fmtDouble(score)
           << ",\"bits\":" << doubleBits(score) << "}";
        return os.str();
    }
    if (op == "f7.warmth_color" && tok.size() >= 3u) {
        const int val = static_cast<int>(parseI64(tok[2]));
        const R8RgbColor base = r8PressureWarmthBaseColor(val, true);
        const R8RgbColor lighter = r8PressureWarmthColor(val, true);
        const R8ForceSensorRgb compat = r8ForceSensorWarmthColor(R8ForceSensorProtocol::Nvl8ZoneEcPage2, val);
        os << "\"ok\":true,\"base\":[" << static_cast<unsigned>(base.r) << ","
           << static_cast<unsigned>(base.g) << "," << static_cast<unsigned>(base.b) << "]"
           << ",\"lighter\":[" << static_cast<unsigned>(lighter.r) << ","
           << static_cast<unsigned>(lighter.g) << "," << static_cast<unsigned>(lighter.b) << "]"
           << ",\"compat\":[" << static_cast<unsigned>(compat.r) << ","
           << static_cast<unsigned>(compat.g) << "," << static_cast<unsigned>(compat.b) << "]}";
        return os.str();
    }

    // ------------------------------------------------------------------------
    // FAMILY 8: I3C 0x98 Kit + update_bus + start_transaction + update_slave_status
    // ------------------------------------------------------------------------
    if (op == "f8.i3c_kit_defaults") {
        const R8I3cSelectionKit kit = R8I3cSelectionKit::makeMainWindowDefaults();
        const std::array<std::uint8_t, R8I3cSelectionKit::kRawStructBytes> raw = kit.serializeTo0x98();
        os << "\"ok\":true,\"hex\":\"" << toHexBytes(raw.data(), raw.size()) << "\"}";
        return os.str();
    }
    if (op == "f8.i3c_update_bus" && tok.size() >= 10u) {
        R8I3cSelectionKit kit = R8I3cSelectionKit::makeMainWindowDefaults();
        kit.staticAddrStartShl1 = static_cast<std::uint8_t>(parseU64(tok[2]));
        kit.staticAddrEndShl1 = static_cast<std::uint8_t>(parseU64(tok[3]));
        kit.setHotJoinPolicy(static_cast<std::uint8_t>(parseU64(tok[4])));
        kit.setReqMasterPolicy(static_cast<std::uint8_t>(parseU64(tok[5])));
        kit.setIbiPolicy(static_cast<std::uint8_t>(parseU64(tok[6])));
        kit.masterBcr = static_cast<std::uint8_t>(parseU64(tok[7]));
        kit.masterDcrIndex = static_cast<std::uint32_t>(parseU64(tok[8]));
        kit.spikeFilter = static_cast<std::uint8_t>(parseU64(tok[9]));
        MockI3cUartTransport uart;
        R8I3cUartSession sess(uart, R84S10Mode::SafeHardwareWrite);
        (void)sess.openMatchingStm32();
        R8I3cMasterController master(sess, kit, R84S10Mode::SafeHardwareWrite);
        const int rc = master.updateBus();
        std::string fhex;
        if (!uart.sentFrames_.empty()) {
            fhex = toHexBytes(uart.sentFrames_[0].data(), 64u);
        }
        os << "\"ok\":true,\"err\":" << rc << ",\"frame\":\"" << fhex << "\"}";
        return os.str();
    }
    if (op == "f8.i3c_start_tx" && tok.size() >= 9u) {
        R8I3cTransactionRequest req;
        req.startTxMode = static_cast<std::uint32_t>(parseU64(tok[2]));
        req.isI2c = (parseI64(tok[3]) != 0);
        req.addr7 = static_cast<std::uint8_t>(parseU64(tok[4]));
        req.wrLen = static_cast<std::uint8_t>(parseU64(tok[5]));
        req.rdLen = static_cast<std::uint8_t>(parseU64(tok[6]));
        req.wrPayload = fromHexBytes(tok[7]);
        const int replay = static_cast<int>(parseI64(tok[8]));
        MockI3cUartTransport uart;
        R8I3cUartSession sess(uart, replay ? R84S10Mode::FaithfulElfReplay : R84S10Mode::SafeHardwareWrite);
        (void)sess.openMatchingStm32();
        R8I3cMasterController master(sess, R8I3cSelectionKit::makeMainWindowDefaults(),
                                     replay ? R84S10Mode::FaithfulElfReplay : R84S10Mode::SafeHardwareWrite);
        const R8I3cTransactionResult res = master.startTransaction(req);
        std::string fhex;
        if (!uart.sentFrames_.empty()) {
            fhex = toHexBytes(uart.sentFrames_[0].data(), 64u);
        }
        os << "\"ok\":true,\"err\":" << res.error
           << ",\"sent\":" << (res.frameSent ? 1 : 0)
           << ",\"opcode\":" << static_cast<unsigned>(res.sentOpcode)
           << ",\"frame\":\"" << fhex << "\"}";
        return os.str();
    }
    if (op == "f8.i3c_slave_status" && tok.size() >= 3u) {
        const std::vector<std::uint8_t> raw = fromHexBytes(tok[2]);
        if (raw.size() < 16u) {
            os << "\"ok\":false,\"err\":\"short_payload16\"}";
            return os.str();
        }
        MockI3cUartTransport uart;
        uart.hasStatus16_ = true;
        std::memcpy(uart.status16_, raw.data(), 16u);
        R8I3cUartSession sess(uart, R84S10Mode::SafeHardwareWrite);
        (void)sess.openMatchingStm32();
        R8I3cSlaveController slave(sess, R8I3cSelectionKit::makeMainWindowDefaults(), R84S10Mode::SafeHardwareWrite);
        R8I3cSlaveStatus st;
        const int rc = slave.updateSlaveStatus(&st);
        os << "\"ok\":true,\"err\":" << rc
           << ",\"ddrCrc\":" << (st.ddrCrcError ? 1 : 0)
           << ",\"ddrFatal\":" << (st.ddrFatalError ? 1 : 0)
           << ",\"ddrPar\":" << (st.ddrParError ? 1 : 0)
           << ",\"addrAssigned\":" << (st.addressAssigned ? 1 : 0)
           << ",\"i3cMode\":" << (st.i3cMode ? 1 : 0)
           << ",\"parErr\":" << (st.parError ? 1 : 0)
           << ",\"roleChanged\":" << (st.roleChanged ? 1 : 0)
           << ",\"tBitErr\":" << (st.slaveTBitError ? 1 : 0)
           << ",\"inWrite\":" << (st.slaveInWrite ? 1 : 0)
           << ",\"inRead\":" << (st.slaveInRead ? 1 : 0)
           << ",\"readDone\":" << (st.slaveReadDone ? 1 : 0)
           << ",\"writeReady\":" << (st.slaveWriteReady ? 1 : 0)
           << ",\"curOff\":" << static_cast<unsigned>(st.currentOffset)
           << ",\"newAddr\":" << static_cast<unsigned>(st.newAssignedAddress)
           << ",\"bytesSent\":" << static_cast<unsigned>(st.bytesSent)
           << ",\"bytesWritten\":" << static_cast<unsigned>(st.bytesWrittenTo)
           << ",\"curOdr\":" << static_cast<unsigned>(st.currentOutputDataRate)
           << ",\"maxWr\":" << static_cast<unsigned>(st.maxWrLenOut)
           << ",\"maxRd\":" << static_cast<unsigned>(st.maxRdLenOut)
           << ",\"totalSlaves\":" << static_cast<unsigned>(st.totalSlaves)
           << ",\"ibiLen\":" << static_cast<unsigned>(st.ibiLenOut) << "}";
        return os.str();
    }

    os << "\"ok\":false,\"err\":\"unknown_op\"}";
    return os.str();
}

} // namespace

int main() {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::istringstream iss(line);
        std::vector<std::string> tok;
        std::string w;
        while (iss >> w) tok.push_back(w);
        if (tok.empty()) continue;
        std::cout << handleRequest(tok) << '\n';
    }
    std::cout.flush();
    return 0;
}
