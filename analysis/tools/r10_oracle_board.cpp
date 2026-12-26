// SPDX-License-Identifier: GPL-2.0-only
// R10 Track 3 Differential Lockstep Oracle (Worker A: Board / VRM / Fan / SIO / Clamp)
//
// Reads deterministic single-line commands from stdin, executes the rebuilt
// gui/core/ implementations against in-memory mock transports, and emits one
// JSON line per command containing exact outputs, IEEE-754 float/double bit
// patterns, and complete bus/register transaction traces.
//
// Build (Windows Static Clang, strictly under .tmp-codex/tmp/r10-ls-board/):
//   clang++ -std=c++11 -static -O2 -DNDEBUG -Wall -Wextra -Werror \
//     -Igui/core analysis/tools/r10_oracle_board.cpp ...
// Cross-compile check (Linux LP64 glibc 2.28):
//   zig c++ -target x86_64-linux-gnu.2.28 -std=c++11 -O2 -DNDEBUG \
//     -Wall -Wextra -Werror -Igui/core -c analysis/tools/r10_oracle_board.cpp

#include "r8_bus_vrm.h"
#include "r8_hw_transport.h"
#include "r8_unported_panels.h"
#include "r84_s02a_board_vrm.h"
#include "r84_s02b_board_eng.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace octool::core;
namespace s02a = octool::core::s02a;

static std::uint64_t f64ToBits(double v) {
    std::uint64_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static double bitsToF64(std::uint64_t bits) {
    double v = 0.0;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

static std::uint32_t f32ToBits(float v) {
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static float bitsToF32(std::uint32_t bits) {
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

static std::string hexU64(std::uint64_t v) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(16) << v;
    return oss.str();
}

static std::string hexU32(std::uint32_t v) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(8) << v;
    return oss.str();
}

static std::string hexBytes(const std::uint8_t *data, std::size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2u);
    for (std::size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4u) & 0x0Fu]);
        out.push_back(kHex[data[i] & 0x0Fu]);
    }
    return out;
}

static std::vector<std::uint8_t> parseHexBytes(const std::string &hex) {
    std::vector<std::uint8_t> out;
    if (hex == "-" || hex.empty()) return out;
    for (std::size_t i = 0; i + 1u < hex.size(); i += 2u) {
        const std::string byteStr = hex.substr(i, 2u);
        const unsigned long v = std::strtoul(byteStr.c_str(), nullptr, 16);
        out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    }
    return out;
}

static std::uint64_t parseU64(const std::string &tok) {
    return static_cast<std::uint64_t>(std::strtoull(tok.c_str(), nullptr, 0));
}

static std::int64_t parseI64(const std::string &tok) {
    return static_cast<std::int64_t>(std::strtoll(tok.c_str(), nullptr, 0));
}

static std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 4u);
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// ===========================================================================
// Mock Virtual Transports (zero real hardware I/O, full trace recording)
// ===========================================================================

class MockClock final : public R8Clock {
public:
    MockClock() : now_(0u) {}
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }
    std::uint64_t now_;
};

struct SmbOp {
    std::string op;
    std::uint8_t addr;
    std::uint8_t reg;
    std::uint32_t val;
    std::string hex;
};

struct EcOp {
    std::string op;
    std::uint8_t bank;
    std::uint8_t off;
    std::uint8_t val;
};

struct IoOp {
    std::string op;
    std::uint16_t port;
    std::uint8_t val;
};

struct HwmOp {
    std::string op;
    std::uint8_t bank;
    std::uint8_t reg;
    std::uint8_t val;
};

class MockSmbusTransport final : public R8SmbusI2cTransport {
public:
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> bytes;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint16_t> words;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::vector<std::uint8_t>> blocks;
    // Optional clkgen_9595 virtual register backing (slave 0xD2, reg selector via 0xD0 BE16)
    bool clkgen9595Backing = false;
    std::uint16_t clkgenLatchedReg = 0u;
    std::map<std::uint16_t, std::uint8_t> clkgenRegs;
    std::vector<SmbOp> log;

    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag) override {
        (void)address;
        if (diag) *diag = R8BusStatus{};
        return R8BusProbeStatus::Hit;
    }

    int readByte(std::uint8_t address, std::uint8_t command,
                 std::uint8_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        std::uint8_t v = 0u;
        if (clkgen9595Backing && address == 0xD2u && command == 0xD2u) {
            const auto it = clkgenRegs.find(clkgenLatchedReg);
            if (it != clkgenRegs.end()) v = it->second;
        } else {
            const auto it = bytes.find(std::make_pair(address, command));
            if (it != bytes.end()) v = it->second;
        }
        out = v;
        SmbOp e;
        e.op = "RB"; e.addr = address; e.reg = command; e.val = v;
        log.push_back(e);
        return 0;
    }

    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (clkgen9595Backing && address == 0xD2u && command == 0xD2u) {
            clkgenRegs[clkgenLatchedReg] = value;
        } else {
            bytes[std::make_pair(address, command)] = value;
        }
        SmbOp e;
        e.op = "WB"; e.addr = address; e.reg = command; e.val = value;
        log.push_back(e);
        return 0;
    }

    int readWord(std::uint8_t address, std::uint8_t command,
                 std::uint16_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        std::uint16_t v = 0u;
        const auto it = words.find(std::make_pair(address, command));
        if (it != words.end()) v = it->second;
        out = v;
        SmbOp e;
        e.op = "RW"; e.addr = address; e.reg = command; e.val = v;
        log.push_back(e);
        return 0;
    }

    int writeWord(std::uint8_t address, std::uint8_t command,
                  std::uint16_t value, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (clkgen9595Backing && address == 0xD2u && command == 0xD0u) {
            clkgenLatchedReg = static_cast<std::uint16_t>(((value & 0xFFu) << 8u) | ((value >> 8u) & 0xFFu));
        } else {
            words[std::make_pair(address, command)] = value;
        }
        SmbOp e;
        e.op = "WW"; e.addr = address; e.reg = command; e.val = value;
        log.push_back(e);
        return 0;
    }

    int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (!cmd || cmdLen == 0 || !out) return -EINVAL;
        std::memset(out, 0, outLen);
        const std::uint8_t reg = cmd[0];
        const auto it = blocks.find(std::make_pair(address, reg));
        if (it != blocks.end()) {
            const std::size_t n = (it->second.size() < outLen) ? it->second.size() : outLen;
            if (n > 0u) std::memcpy(out, it->second.data(), n);
        }
        SmbOp e;
        e.op = "RBLK"; e.addr = address; e.reg = reg; e.val = static_cast<std::uint32_t>(outLen);
        e.hex = hexBytes(out, outLen);
        log.push_back(e);
        return 0;
    }

    int writeBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (!cmd || cmdLen == 0) return -EINVAL;
        const std::uint8_t reg = cmd[0];
        std::vector<std::uint8_t> v;
        if (data && dataLen > 0u) v.assign(data, data + dataLen);
        blocks[std::make_pair(address, reg)] = v;
        SmbOp e;
        e.op = "WBLK"; e.addr = address; e.reg = reg; e.val = static_cast<std::uint32_t>(dataLen);
        e.hex = hexBytes(v.data(), v.size());
        log.push_back(e);
        return 0;
    }

    int resetController() override { return 0; }
};

class MockEcTransport final : public R8EcTransport {
public:
    MockEcTransport()
        : stopCount(0u), startCount(0u), mailboxBacking(false), mfrSubLatched(0u),
          mfrPage(0u) {}

    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> ram;
    std::vector<EcOp> log;
    unsigned stopCount;
    unsigned startCount;

    // Optional EC-SMBus Bank 0 mailbox backing for R8Am5VrmController (vrm192c)
    bool mailboxBacking;
    std::uint8_t mfrSubLatched;
    std::uint8_t mfrPage;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> mbBytes;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint16_t> mbWords;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::vector<std::uint8_t>> mbBlocks;
    // Per-(page, sub) 16-bit MFR values returned on 0xCD reads when mailboxBacking is on
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint16_t> mfrValues;
    std::vector<SmbOp> mbLog;

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        const auto it = ram.find(std::make_pair(bank, offset));
        out = (it != ram.end()) ? it->second : 0u;
        EcOp e;
        e.op = "R"; e.bank = bank; e.off = offset; e.val = out;
        log.push_back(e);
        return 0;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ram[std::make_pair(bank, offset)] = value;
        EcOp e;
        e.op = "W"; e.bank = bank; e.off = offset; e.val = value;
        log.push_back(e);

        if (mailboxBacking && bank == 0u && offset == 0x00u && value != 0u) {
            handleMailboxOp(value);
        }
        return 0;
    }

    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t lo = 0u, hi = 0u;
        readEcRamByte(bank, offset, lo);
        readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        out = static_cast<std::uint16_t>(lo | (static_cast<unsigned>(hi) << 8u));
        return 0;
    }

    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xFFu));
        writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
        return 0;
    }

    int stopEc() override {
        ++stopCount;
        ram[std::make_pair(static_cast<std::uint8_t>(4u), static_cast<std::uint8_t>(0u))] = 0x00u;
        EcOp e;
        e.op = "W"; e.bank = 4u; e.off = 0u; e.val = 0x00u;
        log.push_back(e);
        return 0;
    }

    int startEc() override {
        ++startCount;
        ram[std::make_pair(static_cast<std::uint8_t>(4u), static_cast<std::uint8_t>(0u))] = 0x02u;
        EcOp e;
        e.op = "W"; e.bank = 4u; e.off = 0u; e.val = 0x02u;
        log.push_back(e);
        return 0;
    }

    int readEcI2c(std::uint8_t addr, std::uint8_t reg, std::uint8_t *buf, std::size_t len) override {
        (void)addr; (void)reg;
        if (buf && len > 0u) std::memset(buf, 0, len);
        return 0;
    }

    int writeEcI2c(std::uint8_t addr, std::uint8_t reg, const std::uint8_t *buf, std::size_t len) override {
        (void)addr; (void)reg; (void)buf; (void)len;
        return 0;
    }

private:
    std::uint8_t rawRam(std::uint8_t off) const {
        const auto it = ram.find(std::make_pair(static_cast<std::uint8_t>(0u), off));
        return (it != ram.end()) ? it->second : 0u;
    }

    void handleMailboxOp(std::uint8_t opcode) {
        const std::uint8_t addr = rawRam(0x02u);
        const std::uint8_t reg = rawRam(0x03u);
        const std::uint8_t len = rawRam(0x24u);
        SmbOp e;
        e.addr = addr;
        e.reg = reg;
        e.val = 0u;

        if (opcode == 0x06u) { // Write Byte
            const std::uint8_t v = rawRam(0x04u);
            if (reg == 0x00u) mfrPage = v;
            mbBytes[std::make_pair(addr, reg)] = v;
            e.op = "WB"; e.val = v;
            mbLog.push_back(e);
        } else if (opcode == 0x07u) { // Read Byte
            const auto it = mbBytes.find(std::make_pair(addr, reg));
            const std::uint8_t v = (it != mbBytes.end()) ? it->second : 0u;
            ram[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x04u))] = v;
            e.op = "RB"; e.val = v;
            mbLog.push_back(e);
        } else if (opcode == 0x08u) { // Write Word
            const std::uint16_t v = static_cast<std::uint16_t>(
                rawRam(0x04u) | (static_cast<unsigned>(rawRam(0x05u)) << 8u));
            mbWords[std::make_pair(addr, reg)] = v;
            e.op = "WW"; e.val = v;
            mbLog.push_back(e);
        } else if (opcode == 0x09u) { // Read Word
            const auto it = mbWords.find(std::make_pair(addr, reg));
            const std::uint16_t v = (it != mbWords.end()) ? it->second : 0u;
            ram[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x04u))] =
                static_cast<std::uint8_t>(v & 0xFFu);
            ram[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x05u))] =
                static_cast<std::uint8_t>((v >> 8u) & 0xFFu);
            e.op = "RW"; e.val = v;
            mbLog.push_back(e);
        } else if (opcode == 0x0Au) { // Write Block
            std::vector<std::uint8_t> d(len, 0u);
            for (std::uint8_t i = 0; i < len; ++i) d[i] = rawRam(static_cast<std::uint8_t>(0x04u + i));
            mbBlocks[std::make_pair(addr, reg)] = d;
            if (reg == 0xCDu && len >= 4u) {
                if (d[0] == 0x00u) {
                    mfrSubLatched = d[1];
                } else if (d[0] == 0x01u) {
                    const std::uint16_t val = static_cast<std::uint16_t>(
                        d[2] | (static_cast<unsigned>(d[3]) << 8u));
                    mfrValues[std::make_pair(mfrPage, d[1])] = val;
                }
            }
            e.op = "WBLK"; e.val = len; e.hex = hexBytes(d.data(), d.size());
            mbLog.push_back(e);
        } else if (opcode == 0x0Bu) { // Read Block
            std::vector<std::uint8_t> d(len, 0u);
            if (reg == 0xCDu && len >= 4u) {
                const auto mit = mfrValues.find(std::make_pair(mfrPage, mfrSubLatched));
                if (mit != mfrValues.end()) {
                    d[0] = 0x00u;
                    d[1] = mfrSubLatched;
                    d[2] = static_cast<std::uint8_t>(mit->second & 0xFFu);
                    d[3] = static_cast<std::uint8_t>((mit->second >> 8u) & 0xFFu);
                } else {
                    const auto bit = mbBlocks.find(std::make_pair(addr, reg));
                    if (bit != mbBlocks.end()) {
                        const std::size_t n = (bit->second.size() < len) ? bit->second.size() : len;
                        for (std::size_t i = 0; i < n; ++i) d[i] = bit->second[i];
                    }
                }
            } else {
                const auto bit = mbBlocks.find(std::make_pair(addr, reg));
                if (bit != mbBlocks.end()) {
                    const std::size_t n = (bit->second.size() < len) ? bit->second.size() : len;
                    for (std::size_t i = 0; i < n; ++i) d[i] = bit->second[i];
                }
            }
            for (std::uint8_t i = 0; i < len; ++i) {
                ram[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x04u + i))] = d[i];
            }
            e.op = "RBLK"; e.val = len; e.hex = hexBytes(d.data(), d.size());
            mbLog.push_back(e);
        }
        ram[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x00u))] = 0x00u;
        ram[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x01u))] = 0x80u;
    }
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    MockLowLevelBus()
        : ioW1cPort(0u), hwmIndexPort(0u), hwmCurBank(0u), hwmCurReg(0u),
          sbRmiBacking(false), sbRmiBase(0x0B20u), sbRmiLatchedReg(0u),
          sbRmiLatchedProto(0u), sbRmiLatchedData0(0u), sbRmiLatchedAddr(0u),
          sbRmiProcReadIdx(0u) {}

    MockClock clk;
    std::uint16_t ioW1cPort;
    std::map<std::uint16_t, std::vector<std::uint8_t>> ioReadQueues;
    std::map<std::uint16_t, std::uint8_t> ioState;
    std::vector<IoOp> ioLog;

    // Optional Nuvoton HWM banked backing (when hwmIndexPort != 0)
    std::uint16_t hwmIndexPort;
    std::uint8_t hwmCurBank;
    std::uint8_t hwmCurReg;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> hwmRam;
    std::vector<HwmOp> hwmLog;

    // Optional PCI config backing
    std::map<std::uint32_t, std::uint32_t> pciCfg;

    // Optional SB-RMI register & process-call backing on smbBase
    bool sbRmiBacking;
    std::uint16_t sbRmiBase;
    std::uint8_t sbRmiLatchedReg;
    std::uint8_t sbRmiLatchedProto;
    std::uint8_t sbRmiLatchedData0;
    std::uint8_t sbRmiLatchedAddr;
    std::map<std::uint8_t, std::uint8_t> sbRmiRegs;
    std::vector<std::uint8_t> sbRmiProcReply;
    std::size_t sbRmiProcReadIdx;
    std::vector<std::string> sbRmiOps;

    int checkpoint() const override { return 0; }

    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        (void)width;
        std::uint8_t v = 0u;
        if (hwmIndexPort != 0u && port == static_cast<std::uint16_t>(hwmIndexPort + 1u)) {
            const auto it = hwmRam.find(std::make_pair(hwmCurBank, hwmCurReg));
            v = (it != hwmRam.end()) ? it->second : 0u;
            HwmOp ho;
            ho.op = "R"; ho.bank = hwmCurBank; ho.reg = hwmCurReg; ho.val = v;
            hwmLog.push_back(ho);
        } else if (sbRmiBacking && port >= sbRmiBase && port <= static_cast<std::uint16_t>(sbRmiBase + 0x0Fu)) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - sbRmiBase);
            if (off == 0x0Eu) {
                v = 0x02u; // Done!
            } else if (off == 0x09u) {
                v = 0x00u; // No error!
            } else if (off == 0x00u) {
                if (sbRmiLatchedProto == 0x03u) {
                    if (sbRmiProcReadIdx < sbRmiProcReply.size()) {
                        v = sbRmiProcReply[sbRmiProcReadIdx++];
                    }
                } else {
                    const auto rit = sbRmiRegs.find(sbRmiLatchedReg);
                    v = (rit != sbRmiRegs.end()) ? rit->second : 0u;
                    std::ostringstream oss;
                    oss << "R:" << static_cast<unsigned>(sbRmiLatchedReg) << ":" << static_cast<unsigned>(v);
                    sbRmiOps.push_back(oss.str());
                }
            } else {
                const auto sit = ioState.find(port);
                v = (sit != ioState.end()) ? sit->second : 0u;
            }
        } else {
            const auto qit = ioReadQueues.find(port);
            if (qit != ioReadQueues.end() && !qit->second.empty()) {
                v = qit->second.front();
                if (qit->second.size() > 1u) qit->second.erase(qit->second.begin());
            } else {
                const auto sit = ioState.find(port);
                if (sit != ioState.end()) v = sit->second;
            }
        }
        out = v;
        IoOp e;
        e.op = "R8"; e.port = port; e.val = v;
        ioLog.push_back(e);
        return 0;
    }

    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        (void)width;
        const std::uint8_t v = static_cast<std::uint8_t>(value & 0xFFu);
        if (ioW1cPort != 0u && port == ioW1cPort) {
            const auto it = ioState.find(port);
            const std::uint8_t cur = (it != ioState.end()) ? it->second : 0u;
            ioState[port] = static_cast<std::uint8_t>(cur & static_cast<std::uint8_t>(~v));
        } else {
            ioState[port] = v;
        }
        IoOp e;
        e.op = "W8"; e.port = port; e.val = v;
        ioLog.push_back(e);

        if (hwmIndexPort != 0u) {
            if (port == hwmIndexPort) {
                hwmCurReg = v;
            } else if (port == static_cast<std::uint16_t>(hwmIndexPort + 1u)) {
                if (hwmCurReg == 0x4Eu) {
                    hwmCurBank = v;
                } else {
                    hwmRam[std::make_pair(hwmCurBank, hwmCurReg)] = v;
                    HwmOp ho;
                    ho.op = "W"; ho.bank = hwmCurBank; ho.reg = hwmCurReg; ho.val = v;
                    hwmLog.push_back(ho);
                }
            }
        }

        if (sbRmiBacking && port >= sbRmiBase && port <= static_cast<std::uint16_t>(sbRmiBase + 0x0Fu)) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - sbRmiBase);
            if (off == 0x05u) sbRmiLatchedAddr = v;
            else if (off == 0x03u) sbRmiLatchedReg = v;
            else if (off == 0x02u) {
                sbRmiLatchedProto = v;
                if (v == 0x03u) sbRmiProcReadIdx = 0u;
            } else if (off == 0x00u) {
                sbRmiLatchedData0 = v;
            } else if (off == 0x04u && (v & 0x80u) != 0u) {
                if (sbRmiLatchedProto == 0x08u) {
                    sbRmiRegs[sbRmiLatchedReg] = sbRmiLatchedData0;
                    std::ostringstream oss;
                    oss << "W:" << static_cast<unsigned>(sbRmiLatchedReg)
                        << ":" << static_cast<unsigned>(sbRmiLatchedData0);
                    sbRmiOps.push_back(oss.str());
                }
            }
        }
        return 0;
    }

    int ecRead(std::uint8_t index, std::uint8_t &out) override { (void)index; out = 0u; return 0; }
    int ecWrite(std::uint8_t index, std::uint8_t value) override { (void)index; (void)value; return 0; }
    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override { (void)phys; (void)width; out = 0u; return 0; }
    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override { (void)phys; (void)width; (void)value; return 0; }

    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        (void)width;
        const std::uint32_t key = ((bus & 0xFFu) << 20u) | ((dev & 0x1Fu) << 15u) |
                                  ((fn & 0x7u) << 12u) | (off & 0xFFFu);
        const auto it = pciCfg.find(key);
        out = (it != pciCfg.end()) ? it->second : 0xFFFFFFFFu;
        return 0;
    }

    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        (void)bus; (void)dev; (void)fn; (void)off; (void)width; (void)value;
        return 0;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override { (void)cpu; (void)reg; out = 0u; return 0; }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override { (void)cpu; (void)reg; (void)value; return 0; }
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        (void)cpu; (void)leaf; (void)subleaf;
        return CpuIdReply{};
    }
    R8Clock &clock() override { return clk; }
};

class MockSioTransport final : public IR84SioTransport {
public:
    MockSioTransport() : smbBase_(0x0B20u) {}
    std::uint16_t smbBase_;
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> hwm;
    std::vector<HwmOp> hwmLog;

    int readConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t &out) override {
        (void)ldn;
        if (reg == 0x66u) { out = static_cast<std::uint8_t>((smbBase_ >> 8u) & 0xFFu); return 0; }
        if (reg == 0x67u) { out = static_cast<std::uint8_t>(smbBase_ & 0xFFu); return 0; }
        out = 0u;
        return 0;
    }
    int writeConfigReg(std::uint8_t ldn, std::uint8_t reg, std::uint8_t val) override {
        (void)ldn; (void)reg; (void)val;
        return 0;
    }
    int readHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t &out) override {
        const auto it = hwm.find(std::make_pair(bank, reg));
        out = (it != hwm.end()) ? it->second : 0u;
        HwmOp ho;
        ho.op = "R"; ho.bank = bank; ho.reg = reg; ho.val = out;
        hwmLog.push_back(ho);
        return 0;
    }
    int writeHwmReg(std::uint8_t bank, std::uint8_t reg, std::uint8_t val) override {
        hwm[std::make_pair(bank, reg)] = val;
        HwmOp ho;
        ho.op = "W"; ho.bank = bank; ho.reg = reg; ho.val = val;
        hwmLog.push_back(ho);
        return 0;
    }
    std::uint16_t smbBase() const override { return smbBase_; }
    int readSioSmbCfg(std::uint8_t, std::uint8_t &out) override { out = 0u; return 0; }
    int writeSioSmbCfg(std::uint8_t, std::uint8_t) override { return 0; }
    int readSioSmbByte(std::uint8_t, std::uint8_t, std::uint8_t &out) override { out = 0u; return 0; }
    int writeSioSmbByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return 0; }
    int readSioSmbWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0u; return 0; }
    int writeSioSmbWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return 0; }
    int readSioSmbBlock4(std::uint8_t, std::uint8_t, std::uint32_t &out) override { out = 0u; return 0; }
    int scanSioSmbAddresses(std::vector<std::uint8_t> &addrsOut) override { addrsOut.clear(); return 0; }
};

// ===========================================================================
// JSON Serialization Helpers
// ===========================================================================

static void writeSmbLogJson(std::ostringstream &oss, const std::vector<SmbOp> &log) {
    oss << "[";
    for (std::size_t i = 0; i < log.size(); ++i) {
        if (i > 0u) oss << ",";
        oss << "[\"" << log[i].op << "\"," << static_cast<unsigned>(log[i].addr)
            << "," << static_cast<unsigned>(log[i].reg) << ",";
        if (log[i].op == "WBLK" || log[i].op == "RBLK") {
            oss << "\"" << log[i].hex << "\"";
        } else {
            oss << log[i].val;
        }
        oss << "]";
    }
    oss << "]";
}

static void writeEcLogJson(std::ostringstream &oss, const std::vector<EcOp> &log) {
    oss << "[";
    for (std::size_t i = 0; i < log.size(); ++i) {
        if (i > 0u) oss << ",";
        oss << "[\"" << log[i].op << "\"," << static_cast<unsigned>(log[i].bank)
            << "," << static_cast<unsigned>(log[i].off)
            << "," << static_cast<unsigned>(log[i].val) << "]";
    }
    oss << "]";
}

static void writeIoLogJson(std::ostringstream &oss, const std::vector<IoOp> &log) {
    oss << "[";
    for (std::size_t i = 0; i < log.size(); ++i) {
        if (i > 0u) oss << ",";
        oss << "[\"" << log[i].op << "\"," << static_cast<unsigned>(log[i].port)
            << "," << static_cast<unsigned>(log[i].val) << "]";
    }
    oss << "]";
}

static void writeHwmLogJson(std::ostringstream &oss, const std::vector<HwmOp> &log) {
    oss << "[";
    for (std::size_t i = 0; i < log.size(); ++i) {
        if (i > 0u) oss << ",";
        oss << "[\"" << log[i].op << "\"," << static_cast<unsigned>(log[i].bank)
            << "," << static_cast<unsigned>(log[i].reg)
            << "," << static_cast<unsigned>(log[i].val) << "]";
    }
    oss << "]";
}

static void parseKvSmbSeed(const std::string &spec, MockSmbusTransport &smb, std::uint8_t defaultAddr) {
    if (spec == "-" || spec.empty()) return;
    std::istringstream iss(spec);
    std::string item;
    while (std::getline(iss, item, ',')) {
        if (item.empty()) continue;
        // Format: B:reg=val | W:reg=val | C:reg16=val
        const std::size_t eq = item.find('=');
        const std::size_t col = item.find(':');
        if (eq == std::string::npos || col == std::string::npos || col >= eq) continue;
        const char kind = item[0];
        const unsigned reg = static_cast<unsigned>(std::strtoul(item.substr(col + 1u, eq - col - 1u).c_str(), nullptr, 16));
        const unsigned val = static_cast<unsigned>(std::strtoul(item.substr(eq + 1u).c_str(), nullptr, 16));
        if (kind == 'B') {
            smb.bytes[std::make_pair(defaultAddr, static_cast<std::uint8_t>(reg & 0xFFu))] =
                static_cast<std::uint8_t>(val & 0xFFu);
        } else if (kind == 'W') {
            smb.words[std::make_pair(defaultAddr, static_cast<std::uint8_t>(reg & 0xFFu))] =
                static_cast<std::uint16_t>(val & 0xFFFFu);
        } else if (kind == 'C') {
            smb.clkgenRegs[static_cast<std::uint16_t>(reg & 0xFFFFu)] =
                static_cast<std::uint8_t>(val & 0xFFu);
        }
    }
}

static void parseKvBankRegSeed(const std::string &spec,
                               std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> &ram) {
    if (spec == "-" || spec.empty()) return;
    std::istringstream iss(spec);
    std::string item;
    while (std::getline(iss, item, ',')) {
        if (item.empty()) continue;
        // Format: bank:off=val (hex)
        const std::size_t col = item.find(':');
        const std::size_t eq = item.find('=');
        if (col == std::string::npos || eq == std::string::npos || col >= eq) continue;
        const std::uint8_t bank = static_cast<std::uint8_t>(std::strtoul(item.substr(0u, col).c_str(), nullptr, 16) & 0xFFu);
        const std::uint8_t off = static_cast<std::uint8_t>(std::strtoul(item.substr(col + 1u, eq - col - 1u).c_str(), nullptr, 16) & 0xFFu);
        const std::uint8_t val = static_cast<std::uint8_t>(std::strtoul(item.substr(eq + 1u).c_str(), nullptr, 16) & 0xFFu);
        ram[std::make_pair(bank, off)] = val;
    }
}

// ===========================================================================
// Command Dispatchers
// ===========================================================================

static std::string handleVrm3701(const std::vector<std::string> &toks) {
    // VRM3701 <op> <mode:safe|replay> <rail:1..3> <arg> <seed>
    if (toks.size() < 6u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    const R8ExecutionMode mode = (toks[2] == "replay")
        ? R8ExecutionMode::FaithfulElfReplay
        : R8ExecutionMode::SafeHardwareWrite;
    const unsigned rail = static_cast<unsigned>(parseU64(toks[3]));
    const std::string &argStr = toks[4];
    const std::string &seed = toks[5];

    if (op == "decode_lin11") {
        const std::uint16_t raw = static_cast<std::uint16_t>(parseU64(argStr) & 0xFFFFu);
        const double v = r8DecodeLinear11(raw, mode);
        std::ostringstream oss;
        oss << "{\"ok\":true,\"val\":" << std::setprecision(17) << v
            << ",\"f64_hex\":\"" << hexU64(f64ToBits(v)) << "\"}";
        return oss.str();
    }

    MockSmbusTransport smb;
    MockEcTransport ec;
    parseKvSmbSeed(seed, smb, 0x40u);
    R8Vrm3701 vrm(R8Vrm2308BusMode::Ec, &smb, &ec, 0x40u, mode);

    R8VrmTransferResult res;
    if (op == "rd_vcore") res = vrm.readVcore(rail);
    else if (op == "wr_vcore") res = vrm.writeVcore(rail, static_cast<int>(parseI64(argStr)));
    else if (op == "rd_offset") res = vrm.readOffset(rail);
    else if (op == "wr_offset") res = vrm.writeOffset(rail, static_cast<int>(parseI64(argStr)));
    else if (op == "rd_ocp") res = vrm.readOcp(rail);
    else if (op == "wr_ocp") res = vrm.writeOcp(rail, std::strtod(argStr.c_str(), nullptr));
    else if (op == "rd_ll") res = vrm.readLoadline(rail);
    else if (op == "wr_ll") res = vrm.writeLoadline(rail, static_cast<int>(parseI64(argStr)));
    else if (op == "get_v") res = vrm.getVout(rail);
    else if (op == "get_i") res = vrm.getIout(rail);
    else if (op == "get_p") res = vrm.getPout(rail);
    else if (op == "get_t") res = vrm.getTemp(rail);
    else if (op == "get_vin") res = vrm.getVin(rail);
    else if (op == "get_iin") res = vrm.getIin(rail);
    else if (op == "get_pin") res = vrm.getPin(rail);
    else return "{\"err\":\"unknown_vrm3701_op\"}";

    std::ostringstream oss;
    oss << "{\"ok\":true,\"error\":" << res.error
        << ",\"raw\":" << res.rawValue
        << ",\"val\":" << std::setprecision(17) << res.scaledValue
        << ",\"f64_hex\":\"" << hexU64(f64ToBits(res.scaledValue)) << "\""
        << ",\"ec_stops\":" << ec.stopCount
        << ",\"ec_starts\":" << ec.startCount
        << ",\"smb\":";
    writeSmbLogJson(oss, smb.log);
    oss << "}";
    return oss.str();
}

static std::string handleVrm2825(const std::vector<std::string> &toks) {
    // VRM2825 <op> <mode:safe|replay> <rail:1..3> <arg> <seed> [w78_init_hex]
    if (toks.size() < 6u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    const R8ExecutionMode mode = (toks[2] == "replay")
        ? R8ExecutionMode::FaithfulElfReplay
        : R8ExecutionMode::SafeHardwareWrite;
    const unsigned rail = static_cast<unsigned>(parseU64(toks[3]));
    const std::string &argStr = toks[4];
    const std::string &seed = toks[5];

    MockSmbusTransport smb;
    MockEcTransport ec;
    R8Vrm2825 vrm(&smb, &ec, 0x42u, mode);
    if (toks.size() >= 7u && toks[6] != "-") {
        smb.words[std::make_pair(static_cast<std::uint8_t>(0x42u), static_cast<std::uint8_t>(0x78u))] =
            static_cast<std::uint16_t>(parseU64(toks[6]) & 0xFFFFu);
        (void)vrm.initialize();
        smb.log.clear();
        ec.log.clear();
        ec.stopCount = 0u;
        ec.startCount = 0u;
    }
    parseKvSmbSeed(seed, smb, 0x42u);

    R8VrmTransferResult res;
    if (op == "rd_vcore") res = vrm.readVcore(rail);
    else if (op == "wr_vcore") res = vrm.writeVcore(rail, static_cast<int>(parseI64(argStr)));
    else if (op == "rd_offset") res = vrm.readOffset(rail);
    else if (op == "wr_offset") res = vrm.writeOffset(rail, static_cast<int>(parseI64(argStr)));
    else if (op == "rd_ocp") res = vrm.readOcp(rail);
    else if (op == "wr_ocp") res = vrm.writeOcp(rail, std::strtod(argStr.c_str(), nullptr));
    else if (op == "rd_ll") res = vrm.readLoadline(rail);
    else if (op == "wr_ll") res = vrm.writeLoadline(rail, static_cast<int>(parseI64(argStr)));
    else if (op == "rd_vmin") res = vrm.readVmin();
    else if (op == "wr_vmin") res = vrm.writeVmin(static_cast<int>(parseI64(argStr)));
    else if (op == "rd_vmax") res = vrm.readVmax();
    else if (op == "wr_vmax") res = vrm.writeVmax(static_cast<int>(parseI64(argStr)));
    else if (op == "get_v") res = vrm.getVout(rail);
    else if (op == "get_i") res = vrm.getIout(rail);
    else if (op == "get_p") res = vrm.getPout(rail);
    else if (op == "get_t") res = vrm.getTemp(rail);
    else if (op == "get_vin") res = vrm.getVin(rail);
    else return "{\"err\":\"unknown_vrm2825_op\"}";

    std::ostringstream oss;
    oss << "{\"ok\":true,\"error\":" << res.error
        << ",\"raw\":" << res.rawValue
        << ",\"val\":" << std::setprecision(17) << res.scaledValue
        << ",\"f64_hex\":\"" << hexU64(f64ToBits(res.scaledValue)) << "\""
        << ",\"ec_stops\":" << ec.stopCount
        << ",\"ec_starts\":" << ec.startCount
        << ",\"smb\":";
    writeSmbLogJson(oss, smb.log);
    oss << "}";
    return oss.str();
}

static std::string handleVrm2901(const std::vector<std::string> &toks) {
    // VRM2901 <op:rd_vcore|wr_vcore> <mode:safe|replay> <halo:0|1> <rail:1..4> <arg> <seed>
    if (toks.size() < 7u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    const R8ExecutionMode mode = (toks[2] == "replay")
        ? R8ExecutionMode::FaithfulElfReplay
        : R8ExecutionMode::SafeHardwareWrite;
    const bool halo = (parseU64(toks[3]) != 0u);
    const unsigned rail = static_cast<unsigned>(parseU64(toks[4]));
    const int arg = static_cast<int>(parseI64(toks[5]));
    const std::string &seed = toks[6];

    MockSmbusTransport smb;
    MockEcTransport ec;
    parseKvSmbSeed(seed, smb, 0x48u);
    R8Vrm2901 vrm(&smb, &ec, halo, 0x48u, mode);

    R8VrmTransferResult res;
    if (op == "rd_vcore") res = vrm.readVcore(rail);
    else if (op == "wr_vcore") res = vrm.writeVcore(rail, arg);
    else return "{\"err\":\"unknown_vrm2901_op\"}";

    std::ostringstream oss;
    oss << "{\"ok\":true,\"error\":" << res.error
        << ",\"raw\":" << res.rawValue
        << ",\"val\":" << std::setprecision(17) << res.scaledValue
        << ",\"ec_stops\":" << ec.stopCount
        << ",\"ec_starts\":" << ec.startCount
        << ",\"smb\":";
    writeSmbLogJson(oss, smb.log);
    oss << "}";
    return oss.str();
}

static std::string handleVrm2940(const std::vector<std::string> &toks) {
    // VRM2940 <op> <mode:safe|replay> <arg> <seed>
    if (toks.size() < 5u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    const s02a::S02aExecMode mode = (toks[2] == "replay")
        ? s02a::S02aExecMode::FaithfulElfReplay
        : s02a::S02aExecMode::SafeHardwareWrite;
    const int arg = static_cast<int>(parseI64(toks[3]));
    const std::string &seed = toks[4];

    MockSmbusTransport smb;
    parseKvSmbSeed(seed, smb, 0x40u);
    s02a::S02aStatus st;
    int outVal = 0;
    if (op == "rd_vcore") st = s02a::Vrm2940::readVcoreMv(smb, 0x40u, outVal);
    else if (op == "wr_vcore") st = s02a::Vrm2940::writeVcoreMv(smb, 0x40u, arg, mode);
    else if (op == "rd_ll") st = s02a::Vrm2940::readLoadline(smb, 0x40u, outVal);
    else if (op == "set_ll") st = s02a::Vrm2940::setLoadline(smb, 0x40u, arg);
    else if (op == "rd_ocp1") st = s02a::Vrm2940::readOcp1(smb, 0x40u, outVal);
    else if (op == "wr_ocp1") st = s02a::Vrm2940::writeOcp1(smb, 0x40u, arg);
    else return "{\"err\":\"unknown_vrm2940_op\"}";

    std::ostringstream oss;
    oss << "{\"ok\":true,\"error\":" << st.error
        << ",\"val\":" << outVal
        << ",\"smb\":";
    writeSmbLogJson(oss, smb.log);
    oss << "}";
    return oss.str();
}

static std::string handleVrm132(const std::vector<std::string> &toks) {
    // VRM132 <r8b> <r8c> <r96> <r8d> <r88> <r89> <r97>
    if (toks.size() < 8u) return "{\"err\":\"bad_args\"}";
    const R84VrmTelemetry t = R84VrmReadSaController::computeVrm132Telemetry(
        static_cast<std::uint16_t>(parseU64(toks[1]) & 0xFFFFu),
        static_cast<std::uint16_t>(parseU64(toks[2]) & 0xFFFFu),
        static_cast<std::uint16_t>(parseU64(toks[3]) & 0xFFFFu),
        static_cast<std::uint16_t>(parseU64(toks[4]) & 0xFFFFu),
        static_cast<std::uint16_t>(parseU64(toks[5]) & 0xFFFFu),
        static_cast<std::uint16_t>(parseU64(toks[6]) & 0xFFFFu),
        static_cast<std::uint16_t>(parseU64(toks[7]) & 0xFFFFu));

    std::ostringstream oss;
    oss << std::setprecision(17)
        << "{\"ok\":true"
        << ",\"vout_mv\":" << t.voutMv << ",\"vout_hex\":\"" << hexU64(f64ToBits(t.voutMv)) << "\""
        << ",\"iout_a\":" << t.ioutA << ",\"iout_hex\":\"" << hexU64(f64ToBits(t.ioutA)) << "\""
        << ",\"pout_w\":" << t.poutW << ",\"pout_hex\":\"" << hexU64(f64ToBits(t.poutW)) << "\""
        << ",\"temp_c\":" << t.tempC << ",\"temp_hex\":\"" << hexU64(f64ToBits(t.tempC)) << "\""
        << ",\"vin_mv\":" << t.vinMv << ",\"vin_hex\":\"" << hexU64(f64ToBits(t.vinMv)) << "\""
        << ",\"iin_a\":" << t.iinA << ",\"iin_hex\":\"" << hexU64(f64ToBits(t.iinA)) << "\""
        << ",\"pin_w\":" << t.pinW << ",\"pin_hex\":\"" << hexU64(f64ToBits(t.pinW)) << "\""
        << "}";
    return oss.str();
}

static std::string handleVrm192c(const std::vector<std::string> &toks) {
    // VRM192C <op> ...
    if (toks.size() < 3u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    std::ostringstream oss;
    oss << std::setprecision(17);

    if (op == "decode_lin16" && toks.size() >= 4u) {
        const std::uint16_t raw = static_cast<std::uint16_t>(parseU64(toks[2]) & 0xFFFFu);
        const int exp = static_cast<int>(parseI64(toks[3]));
        const int mv = r8Vrm192cDecodeLinear16Mv(raw, exp);
        oss << "{\"ok\":true,\"mv\":" << mv << "}";
        return oss.str();
    }
    if (op == "encode_lin16" && toks.size() >= 4u) {
        const int mv = static_cast<int>(parseI64(toks[2]));
        const int exp = static_cast<int>(parseI64(toks[3]));
        const std::uint16_t raw = r8Vrm192cEncodeLinear16Mv(mv, exp);
        oss << "{\"ok\":true,\"raw\":" << raw << "}";
        return oss.str();
    }
    if (op == "decode_gll" && toks.size() >= 3u) {
        const std::uint16_t raw = static_cast<std::uint16_t>(parseU64(toks[2]) & 0xFFFFu);
        const double mohm = r8Vrm192cDecodeGamerLl(raw);
        oss << "{\"ok\":true,\"mohm\":" << mohm << ",\"f64_hex\":\"" << hexU64(f64ToBits(mohm)) << "\"}";
        return oss.str();
    }
    if (op == "encode_gll" && toks.size() >= 3u) {
        const double mohm = bitsToF64(parseU64(toks[2]));
        const std::uint16_t raw = r8Vrm192cEncodeGamerLl(mohm);
        oss << "{\"ok\":true,\"raw\":" << raw << "}";
        return oss.str();
    }
    if (op == "decode_freq" && toks.size() >= 3u) {
        const std::uint16_t raw = static_cast<std::uint16_t>(parseU64(toks[2]) & 0xFFFFu);
        const int khz = r8Vrm192cDecodeFrequencyKhz(raw);
        oss << "{\"ok\":true,\"khz\":" << khz << "}";
        return oss.str();
    }
    if (op == "encode_freq" && toks.size() >= 3u) {
        const int khz = static_cast<int>(parseI64(toks[2]));
        const std::uint16_t raw = r8Vrm192cEncodeFrequencyKhz(khz);
        oss << "{\"ok\":true,\"raw\":" << raw << "}";
        return oss.str();
    }
    if (op == "refresh" && toks.size() >= 10u) {
        // VRM192C refresh <vout_mode> <vmin_raw> <vmax_raw> <gll_raw> <iout_raw> <temp_raw> <slew_raw> <freq_raw>
        MockEcTransport ec;
        MockClock clk;
        ec.mailboxBacking = true;
        const std::uint8_t addr = 0x84u;
        ec.mbBytes[std::make_pair(addr, static_cast<std::uint8_t>(0x20u))] =
            static_cast<std::uint8_t>(parseU64(toks[2]) & 0xFFu);
        ec.mbWords[std::make_pair(addr, static_cast<std::uint8_t>(0x2Bu))] =
            static_cast<std::uint16_t>(parseU64(toks[3]) & 0xFFFFu);
        ec.mbWords[std::make_pair(addr, static_cast<std::uint8_t>(0x24u))] =
            static_cast<std::uint16_t>(parseU64(toks[4]) & 0xFFFFu);
        ec.mfrValues[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x07u))] =
            static_cast<std::uint16_t>(parseU64(toks[5]) & 0xFFFFu);
        ec.mfrValues[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x01u))] =
            static_cast<std::uint16_t>(parseU64(toks[6]) & 0xFFFFu);
        ec.mfrValues[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x02u))] =
            static_cast<std::uint16_t>(parseU64(toks[7]) & 0xFFFFu);
        ec.mfrValues[std::make_pair(static_cast<std::uint8_t>(0u), static_cast<std::uint8_t>(0x05u))] =
            static_cast<std::uint16_t>(parseU64(toks[8]) & 0xFFFFu);
        ec.mbWords[std::make_pair(addr, static_cast<std::uint8_t>(0x33u))] =
            static_cast<std::uint16_t>(parseU64(toks[9]) & 0xFFFFu);

        R8Am5VrmController ctl(&ec, &clk, r8Am5VrmVCore0Config());
        const R8Am5VrmOpResult initRes = ctl.initialize();
        ec.mbLog.clear();
        const R8Am5VrmOpResult refRes = ctl.refresh();
        const R8Am5VrmRailState &vc = refRes.state.vcore;
        oss << "{\"ok\":true,\"init_err\":" << initRes.error
            << ",\"error\":" << refRes.error
            << ",\"exp\":" << refRes.state.voutExponent
            << ",\"vmin\":" << vc.vMinMv
            << ",\"vmax\":" << vc.vMaxMv
            << ",\"gll\":" << vc.gamerLlMOhms
            << ",\"gll_hex\":\"" << hexU64(f64ToBits(vc.gamerLlMOhms)) << "\""
            << ",\"iout_scale\":" << vc.ioutScaleIdx
            << ",\"temp_scale\":" << vc.tempScaleIdx
            << ",\"slew_up\":" << vc.slewUpIdx
            << ",\"slew_down\":" << vc.slewDownIdx
            << ",\"freq\":" << vc.frequencyKhz
            << ",\"smb\":";
        writeSmbLogJson(oss, ec.mbLog);
        oss << "}";
        return oss.str();
    }
    if (op == "apply_vcore" && toks.size() >= 10u) {
        // VRM192C apply_vcore <vout_mode> <vmin> <vmax> <gll_f64hex> <iout> <temp> <slew_up> <slew_dn> <freq>
        MockEcTransport ec;
        MockClock clk;
        ec.mailboxBacking = true;
        const std::uint8_t addr = 0x84u;
        ec.mbBytes[std::make_pair(addr, static_cast<std::uint8_t>(0x20u))] =
            static_cast<std::uint8_t>(parseU64(toks[2]) & 0xFFu);
        R8Am5VrmController ctl(&ec, &clk, r8Am5VrmVCore0Config());
        (void)ctl.initialize();
        ec.mbLog.clear();
        R8Am5VrmRailState st;
        st.vMinMv = static_cast<int>(parseI64(toks[3]));
        st.vMaxMv = static_cast<int>(parseI64(toks[4]));
        st.gamerLlMOhms = bitsToF64(parseU64(toks[5]));
        st.ioutScaleIdx = static_cast<int>(parseI64(toks[6]));
        st.tempScaleIdx = static_cast<int>(parseI64(toks[7]));
        st.slewUpIdx = static_cast<int>(parseI64(toks[8]));
        st.slewDownIdx = static_cast<int>(parseI64(toks[9]));
        st.frequencyKhz = (toks.size() >= 11u) ? static_cast<int>(parseI64(toks[10])) : 250;
        const R8Am5VrmOpResult res = ctl.applyRail(0, st);
        oss << "{\"ok\":true,\"error\":" << res.error
            << ",\"w2b\":" << ec.mbWords[std::make_pair(addr, static_cast<std::uint8_t>(0x2Bu))]
            << ",\"w24\":" << ec.mbWords[std::make_pair(addr, static_cast<std::uint8_t>(0x24u))]
            << ",\"w33\":" << ec.mbWords[std::make_pair(addr, static_cast<std::uint8_t>(0x33u))]
            << ",\"smb\":";
        writeSmbLogJson(oss, ec.mbLog);
        oss << "}";
        return oss.str();
    }
    return "{\"err\":\"unknown_vrm192c_op\"}";
}

static std::string handleFanCtl(const std::vector<std::string> &toks) {
    // FAN_CTL <op> <mode:safe|replay> <ch:0..6> <hwm_seed> [args...]
    if (toks.size() < 5u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    const s02a::S02aExecMode mode = (toks[2] == "replay")
        ? s02a::S02aExecMode::FaithfulElfReplay
        : s02a::S02aExecMode::SafeHardwareWrite;
    const std::uint8_t ch = static_cast<std::uint8_t>(parseU64(toks[3]) & 0xFFu);
    const std::string &seed = toks[4];

    MockLowLevelBus bus;
    bus.hwmIndexPort = 0x0295u;
    parseKvBankRegSeed(seed, bus.hwmRam);

    std::ostringstream oss;
    oss << std::setprecision(17);

    if (op == "read_ch") {
        s02a::FanChannelSettings out;
        const s02a::S02aStatus st = s02a::readFanChannel(bus, 0x0295u, ch, out, mode);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"mode\":" << static_cast<unsigned>(out.mode)
            << ",\"manual_duty\":" << static_cast<unsigned>(out.manualDuty)
            << ",\"tsrc\":[" << static_cast<unsigned>(out.tempSrc[0]) << ","
                             << static_cast<unsigned>(out.tempSrc[1]) << ","
                             << static_cast<unsigned>(out.tempSrc[2]) << "]"
            << ",\"temp_comp\":" << (out.tempCompEnable ? 1 : 0)
            << ",\"pwm\":[" << static_cast<unsigned>(out.pwm[0]) << ","
                            << static_cast<unsigned>(out.pwm[1]) << ","
                            << static_cast<unsigned>(out.pwm[2]) << ","
                            << static_cast<unsigned>(out.pwm[3]) << "]"
            << ",\"temp\":[" << static_cast<unsigned>(out.temp[0]) << ","
                             << static_cast<unsigned>(out.temp[1]) << ","
                             << static_cast<unsigned>(out.temp[2]) << ","
                             << static_cast<unsigned>(out.temp[3]) << "]"
            << ",\"temp_tol\":" << static_cast<unsigned>(out.tempTol)
            << ",\"crit_tol\":" << static_cast<unsigned>(out.critTol)
            << ",\"crit_temp\":" << static_cast<unsigned>(out.critTemp)
            << ",\"step_up_t\":" << static_cast<unsigned>(out.stepUpTime)
            << ",\"step_up_v\":" << static_cast<unsigned>(out.stepUpVal)
            << ",\"step_dn_t\":" << static_cast<unsigned>(out.stepDownTime)
            << ",\"step_dn_v\":" << static_cast<unsigned>(out.stepDownVal)
            << ",\"crit_duty\":" << static_cast<unsigned>(out.critDuty)
            << ",\"crit_en\":" << (out.critDutyEnable ? 1 : 0)
            << ",\"sf4_en\":" << (out.smartFan4Enable ? 1 : 0)
            << ",\"hwm\":";
        writeHwmLogJson(oss, bus.hwmLog);
        oss << "}";
        return oss.str();
    }
    if (op == "apply_ch" && toks.size() >= 29u) {
        s02a::FanChannelSettings cfg;
        cfg.mode = static_cast<std::uint8_t>(parseU64(toks[5]));
        cfg.manualDuty = static_cast<std::uint8_t>(parseU64(toks[6]));
        cfg.tempSrc[0] = static_cast<std::uint8_t>(parseU64(toks[7]));
        cfg.tempSrc[1] = static_cast<std::uint8_t>(parseU64(toks[8]));
        cfg.tempSrc[2] = static_cast<std::uint8_t>(parseU64(toks[9]));
        cfg.tempCompEnable = (parseU64(toks[10]) != 0u);
        for (std::size_t i = 0; i < 4u; ++i) cfg.pwm[i] = static_cast<std::uint8_t>(parseU64(toks[11u + i]));
        for (std::size_t i = 0; i < 4u; ++i) cfg.temp[i] = static_cast<std::uint8_t>(parseU64(toks[15u + i]));
        cfg.tempTol = static_cast<std::uint8_t>(parseU64(toks[19]));
        cfg.critTol = static_cast<std::uint8_t>(parseU64(toks[20]));
        cfg.critTemp = static_cast<std::uint8_t>(parseU64(toks[21]));
        cfg.stepUpTime = static_cast<std::uint8_t>(parseU64(toks[22]));
        cfg.stepUpVal = static_cast<std::uint8_t>(parseU64(toks[23]));
        cfg.stepDownTime = static_cast<std::uint8_t>(parseU64(toks[24]));
        cfg.stepDownVal = static_cast<std::uint8_t>(parseU64(toks[25]));
        cfg.critDuty = static_cast<std::uint8_t>(parseU64(toks[26]));
        cfg.critDutyEnable = (parseU64(toks[27]) != 0u);
        cfg.smartFan4Enable = (parseU64(toks[28]) != 0u);

        const s02a::S02aStatus st = s02a::applyFanChannel(bus, 0x0295u, ch, cfg, mode);
        const std::uint8_t bank = s02a::fanChannelTable()[ch < 7u ? ch : 0u].bank;
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"bank\":" << static_cast<unsigned>(bank)
            << ",\"final\":{";
        bool first = true;
        for (const auto &kv : bus.hwmRam) {
            if (!first) oss << ",";
            first = false;
            oss << "\"" << static_cast<unsigned>(kv.first.first) << ":"
                << static_cast<unsigned>(kv.first.second) << "\":"
                << static_cast<unsigned>(kv.second);
        }
        oss << "},\"hwm\":";
        writeHwmLogJson(oss, bus.hwmLog);
        oss << "}";
        return oss.str();
    }
    if (op == "read_telem") {
        s02a::FanLiveTelemetry out;
        const s02a::S02aStatus st = s02a::readFanTelemetry(bus, 0x0295u, ch, out, mode);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"duty_pct\":" << out.dutyPercent
            << ",\"duty_hex\":\"" << hexU64(f64ToBits(out.dutyPercent)) << "\""
            << ",\"rpm\":" << out.rpm
            << ",\"temp_c\":" << out.sourceTempC
            << ",\"hwm\":";
        writeHwmLogJson(oss, bus.hwmLog);
        oss << "}";
        return oss.str();
    }
    if (op == "set_mode" && toks.size() >= 6u) {
        const std::uint8_t fm = static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        const s02a::S02aStatus st = s02a::setFanMode(bus, 0x0295u, ch, fm, mode);
        oss << "{\"ok\":true,\"error\":" << st.error << ",\"hwm\":";
        writeHwmLogJson(oss, bus.hwmLog);
        oss << "}";
        return oss.str();
    }
    if (op == "set_comp" && toks.size() >= 6u) {
        const bool en = (parseU64(toks[5]) != 0u);
        const s02a::S02aStatus st = s02a::setTemperatureComparator(bus, 0x0295u, ch, en, mode);
        oss << "{\"ok\":true,\"error\":" << st.error << ",\"hwm\":";
        writeHwmLogJson(oss, bus.hwmLog);
        oss << "}";
        return oss.str();
    }
    if (op == "init_sio" && toks.size() >= 6u) {
        const bool amdFch = (parseU64(toks[5]) != 0u);
        bus.hwmIndexPort = 0u;
        if (amdFch) {
            const std::uint32_t key = (0u << 20u) | (0x14u << 15u) | (3u << 12u) | 0x00u;
            bus.pciCfg[key] = 0x14B51022u;
        }
        bus.ioReadQueues[0x2Fu] = {0x00u, 0x02u, 0x90u};
        std::uint16_t hwmPort = 0u;
        const s02a::S02aStatus st = s02a::initNuvotonSio(bus, hwmPort, mode);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"hwm_port\":" << hwmPort
            << ",\"io\":";
        writeIoLogJson(oss, bus.ioLog);
        oss << "}";
        return oss.str();
    }
    return "{\"err\":\"unknown_fan_ctl_op\"}";
}

static std::string handleVClamp(const std::vector<std::string> &toks) {
    // VCLAMP <op> <mode:safe|replay> <ec_seed> ...
    if (toks.size() < 4u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    const s02a::S02aExecMode mode = (toks[2] == "replay")
        ? s02a::S02aExecMode::FaithfulElfReplay
        : s02a::S02aExecMode::SafeHardwareWrite;
    MockEcTransport ec;
    parseKvBankRegSeed(toks[3], ec.ram);
    std::ostringstream oss;
    oss << std::setprecision(17);

    if (op == "read_dyn" && toks.size() >= 6u) {
        const bool isArl = (parseU64(toks[4]) != 0u);
        const std::uint8_t base = static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        s02a::VClampDynamicConfig out;
        const s02a::S02aStatus st = s02a::readVClampDynamic(ec, isArl, base, out);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"en\":" << (out.enableDynamic ? 1 : 0)
            << ",\"ceil_hi\":" << out.ceilHighMv
            << ",\"ceil_lo\":" << out.ceilLowMv
            << ",\"ceil_cold\":" << static_cast<unsigned>(out.ceilColdC)
            << ",\"ceil_hot\":" << static_cast<unsigned>(out.ceilHotC)
            << ",\"floor_hi\":" << out.floorHighMv
            << ",\"floor_lo\":" << out.floorLowMv
            << ",\"floor_cold\":" << static_cast<unsigned>(out.floorColdC)
            << ",\"floor_hot\":" << static_cast<unsigned>(out.floorHotC)
            << ",\"ec\":";
        writeEcLogJson(oss, ec.log);
        oss << "}";
        return oss.str();
    }
    if (op == "apply_dyn" && toks.size() >= 15u) {
        s02a::VClampDynamicConfig cfg;
        cfg.isArlVClamp3 = (parseU64(toks[4]) != 0u);
        cfg.bank1Base = static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        cfg.ceilHighMv = std::strtod(toks[6].c_str(), nullptr);
        cfg.ceilLowMv = std::strtod(toks[7].c_str(), nullptr);
        cfg.ceilColdC = static_cast<std::uint8_t>(parseU64(toks[8]) & 0xFFu);
        cfg.ceilHotC = static_cast<std::uint8_t>(parseU64(toks[9]) & 0xFFu);
        cfg.floorHighMv = std::strtod(toks[10].c_str(), nullptr);
        cfg.floorLowMv = std::strtod(toks[11].c_str(), nullptr);
        cfg.floorColdC = static_cast<std::uint8_t>(parseU64(toks[12]) & 0xFFu);
        cfg.floorHotC = static_cast<std::uint8_t>(parseU64(toks[13]) & 0xFFu);
        cfg.enableDynamic = (parseU64(toks[14]) != 0u);

        const s02a::S02aStatus st = s02a::applyVClampDynamic(ec, cfg, mode);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"b1_89\":" << static_cast<unsigned>(ec.ram[std::make_pair(static_cast<std::uint8_t>(1u), static_cast<std::uint8_t>(0x89u))])
            << ",\"b1_9b\":" << static_cast<unsigned>(ec.ram[std::make_pair(static_cast<std::uint8_t>(1u), static_cast<std::uint8_t>(0x9Bu))])
            << ",\"ec\":";
        writeEcLogJson(oss, ec.log);
        oss << "}";
        return oss.str();
    }
    if (op == "read_static" && toks.size() >= 6u) {
        const bool isAmd = (parseU64(toks[4]) != 0u);
        const bool isArl = (parseU64(toks[5]) != 0u);
        s02a::VClampStaticConfig out;
        const s02a::S02aStatus st = s02a::readVClampStatic(ec, isAmd, isArl, out);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"vmin\":" << out.vminMv
            << ",\"vmax\":" << out.vmaxMv
            << ",\"co\":" << out.coMitigatorMv
            << ",\"en\":" << (out.enableStatic ? 1 : 0)
            << ",\"ec\":";
        writeEcLogJson(oss, ec.log);
        oss << "}";
        return oss.str();
    }
    if (op == "apply_static" && toks.size() >= 10u) {
        s02a::VClampStaticConfig cfg;
        cfg.isAmd = (parseU64(toks[4]) != 0u);
        cfg.isArlVClamp3 = (parseU64(toks[5]) != 0u);
        cfg.hasVMax = true;
        cfg.vmaxMv = std::strtod(toks[6].c_str(), nullptr);
        cfg.hasVMin = true;
        cfg.vminMv = std::strtod(toks[7].c_str(), nullptr);
        cfg.hasCoMitigator = cfg.isAmd && !cfg.isArlVClamp3;
        cfg.coMitigatorMv = std::strtod(toks[8].c_str(), nullptr);
        cfg.enableStatic = (parseU64(toks[9]) != 0u);
        const s02a::S02aStatus st = s02a::applyVClampStatic(ec, cfg, mode);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"b1_89\":" << static_cast<unsigned>(ec.ram[std::make_pair(static_cast<std::uint8_t>(1u), static_cast<std::uint8_t>(0x89u))])
            << ",\"ec\":";
        writeEcLogJson(oss, ec.log);
        oss << "}";
        return oss.str();
    }
    if (op == "vlatch_read") {
        double vmin = 0.0, vmax = 0.0;
        std::uint32_t pk = 0u;
        const s02a::S02aStatus st = s02a::readVLatch(ec, mode, vmin, vmax, pk);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"vmin\":" << vmin << ",\"vmin_hex\":\"" << hexU64(f64ToBits(vmin)) << "\""
            << ",\"vmax\":" << vmax << ",\"vmax_hex\":\"" << hexU64(f64ToBits(vmax)) << "\""
            << ",\"pk\":" << pk << "}";
        return oss.str();
    }
    return "{\"err\":\"unknown_vclamp_op\"}";
}

static std::string handleSioSmb(const std::vector<std::string> &toks) {
    // SIO_SMB <op:rd_byte|wr_byte|rd_word|wr_word|rd_block4> <mode:safe|replay> <base> <addr> <reg> <val_or_seed_hex>
    if (toks.size() < 7u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    const R84S02bMode mode = (toks[2] == "replay")
        ? R84S02bMode::FaithfulElfReplay
        : R84S02bMode::SafeHardwareWrite;
    const std::uint16_t base = static_cast<std::uint16_t>(parseU64(toks[3]) & 0xFFFFu);
    const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(toks[4]) & 0xFFu);
    const std::uint8_t reg = static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
    const std::uint32_t arg = static_cast<std::uint32_t>(parseU64(toks[6]) & 0xFFFFFFFFu);

    MockLowLevelBus bus;
    // Configure SIO LDN 0x0B CR 0x60/61 (HWM=0x0290) and CR 0x62/63 (SMB=base)
    bus.ioReadQueues[0x2Fu] = {
        0x00u, 0x02u, 0x00u, 0x90u,
        0x00u, static_cast<std::uint8_t>((base >> 8u) & 0xFFu),
        0x00u, static_cast<std::uint8_t>(base & 0xFFu)
    };
    R84SioLowLevelTransport sio(bus, mode);
    (void)sio.initialize(false);
    bus.ioLog.clear();

    // Seed SMBus completion ports on base (Nuvoton +0x09 Error Status is W1C)
    bus.ioW1cPort = static_cast<std::uint16_t>(base + 0x09u);
    bus.ioState[static_cast<std::uint16_t>(base + 0x0Fu)] = 0x00u;
    bus.ioState[static_cast<std::uint16_t>(base + 0x04u)] = 0x00u;
    bus.ioState[static_cast<std::uint16_t>(base + 0x0Eu)] = 0x02u;
    bus.ioState[static_cast<std::uint16_t>(base + 0x09u)] = 0x00u;

    int rc = 0;
    std::uint32_t outVal = 0u;
    if (op == "rd_byte") {
        bus.ioState[static_cast<std::uint16_t>(base + 0x00u)] = static_cast<std::uint8_t>(arg & 0xFFu);
        std::uint8_t v = 0u;
        rc = sio.readSioSmbByte(addr, reg, v);
        outVal = v;
    } else if (op == "wr_byte") {
        rc = sio.writeSioSmbByte(addr, reg, static_cast<std::uint8_t>(arg & 0xFFu));
    } else if (op == "rd_word") {
        bus.ioState[static_cast<std::uint16_t>(base + 0x00u)] = static_cast<std::uint8_t>(arg & 0xFFu);
        bus.ioState[static_cast<std::uint16_t>(base + 0x01u)] = static_cast<std::uint8_t>((arg >> 8u) & 0xFFu);
        std::uint16_t v = 0u;
        rc = sio.readSioSmbWord(addr, reg, v);
        outVal = v;
    } else if (op == "wr_word") {
        rc = sio.writeSioSmbWord(addr, reg, static_cast<std::uint16_t>(arg & 0xFFFFu));
    } else if (op == "rd_block4") {
        bus.ioState[static_cast<std::uint16_t>(base + 0x00u)] = static_cast<std::uint8_t>(arg & 0xFFu);
        bus.ioState[static_cast<std::uint16_t>(base + 0x01u)] = static_cast<std::uint8_t>((arg >> 8u) & 0xFFu);
        bus.ioState[static_cast<std::uint16_t>(base + 0x02u)] = static_cast<std::uint8_t>((arg >> 16u) & 0xFFu);
        bus.ioState[static_cast<std::uint16_t>(base + 0x03u)] = static_cast<std::uint8_t>((arg >> 24u) & 0xFFu);
        rc = sio.readSioSmbBlock4(addr, reg, outVal);
    } else {
        return "{\"err\":\"unknown_sio_smb_op\"}";
    }

    std::ostringstream oss;
    oss << "{\"ok\":true,\"error\":" << rc
        << ",\"smb_base\":" << sio.smbBase()
        << ",\"val\":" << outVal
        << ",\"io\":";
    writeIoLogJson(oss, bus.ioLog);
    oss << "}";
    return oss.str();
}

static std::string handleSioSbRmi(const std::vector<std::string> &toks) {
    // SIO_SBRMI <op> <mode:safe|replay> <base> <addr> ...
    if (toks.size() < 6u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    const R84S02bMode mode = (toks[2] == "replay")
        ? R84S02bMode::FaithfulElfReplay
        : R84S02bMode::SafeHardwareWrite;
    const std::uint16_t base = static_cast<std::uint16_t>(parseU64(toks[3]) & 0xFFFFu);
    const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(toks[4]) & 0xFFu);

    MockLowLevelBus bus;
    MockSioTransport sio;
    sio.smbBase_ = base;
    R84SioSbRmiTransport rmi(bus, sio);
    (void)rmi.initialize();

    bus.ioW1cPort = static_cast<std::uint16_t>(base + 0x09u);
    bus.ioState[static_cast<std::uint16_t>(base + 0x0Fu)] = 0x00u;
    bus.ioState[static_cast<std::uint16_t>(base + 0x0Du)] = 0x03u;
    bus.ioState[static_cast<std::uint16_t>(base + 0x04u)] = 0x00u;
    bus.ioState[static_cast<std::uint16_t>(base + 0x0Eu)] = 0x02u;
    bus.ioState[static_cast<std::uint16_t>(base + 0x09u)] = 0x00u;

    std::ostringstream oss;
    if (op == "rd_byte" && toks.size() >= 7u) {
        const std::uint8_t reg = static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        const std::uint8_t data = static_cast<std::uint8_t>(parseU64(toks[6]) & 0xFFu);
        bus.ioState[static_cast<std::uint16_t>(base + 0x00u)] = data;
        std::uint8_t out = 0u;
        const int rc = rmi.readRegByte(addr, reg, out);
        oss << "{\"ok\":true,\"error\":" << rc << ",\"val\":" << static_cast<unsigned>(out) << ",\"io\":";
        writeIoLogJson(oss, bus.ioLog);
        oss << "}";
        return oss.str();
    }
    if (op == "wr_byte" && toks.size() >= 7u) {
        const std::uint8_t reg = static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        const std::uint8_t val = static_cast<std::uint8_t>(parseU64(toks[6]) & 0xFFu);
        const int rc = rmi.writeRegByte(addr, reg, val);
        oss << "{\"ok\":true,\"error\":" << rc << ",\"io\":";
        writeIoLogJson(oss, bus.ioLog);
        oss << "}";
        return oss.str();
    }
    if (op == "mailbox" && toks.size() >= 9u) {
        // SIO_SBRMI mailbox <mode> <base> <addr> <cmd> <in4_hex> <status37> <out4_hex>
        const std::uint8_t cmd = static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        const std::vector<std::uint8_t> inVec = parseHexBytes(toks[6]);
        std::array<std::uint8_t, 4> in4 = {{0u, 0u, 0u, 0u}};
        for (std::size_t i = 0; i < 4u && i < inVec.size(); ++i) in4[i] = inVec[i];
        const std::uint8_t st37 = static_cast<std::uint8_t>(parseU64(toks[7]) & 0xFFu);
        const std::vector<std::uint8_t> outVec = parseHexBytes(toks[8]);

        bus.sbRmiBacking = true;
        bus.sbRmiBase = base;
        bus.sbRmiRegs[0x02u] = 0x02u;
        bus.sbRmiRegs[0x37u] = st37;
        for (std::size_t i = 0; i < 4u && i < outVec.size(); ++i) {
            bus.sbRmiRegs[static_cast<std::uint8_t>(0x31u + i)] = outVec[i];
        }

        const R84SbRmiReply rep = rmi.mailboxCmd(addr, cmd, in4, mode);
        oss << "{\"ok\":true,\"error\":" << rep.error
            << ",\"status\":" << static_cast<unsigned>(rep.statusCode)
            << ",\"status_text\":\"" << jsonEscape(rep.statusText) << "\""
            << ",\"payload\":\"" << hexBytes(rep.payload.data(), rep.payload.size()) << "\""
            << ",\"ops\":[";
        for (std::size_t i = 0; i < bus.sbRmiOps.size(); ++i) {
            if (i > 0u) oss << ",";
            oss << "\"" << bus.sbRmiOps[i] << "\"";
        }
        oss << "]}";
        return oss.str();
    }
    if (op == "process_call" && toks.size() >= 8u) {
        // SIO_SBRMI process_call <mode> <base> <addr> <cmd> <wr_hex> <reply9_hex>
        const std::uint8_t cmd = static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        const std::vector<std::uint8_t> wrData = parseHexBytes(toks[6]);
        const std::vector<std::uint8_t> rep9 = parseHexBytes(toks[7]);
        bus.sbRmiBacking = true;
        bus.sbRmiBase = base;
        bus.sbRmiProcReply = rep9;

        const R84SbRmiReply rep = rmi.processCall(addr, cmd, wrData);
        oss << "{\"ok\":true,\"error\":" << rep.error
            << ",\"status\":" << static_cast<unsigned>(rep.statusCode)
            << ",\"attempts\":" << rep.attempts
            << ",\"payload\":\"" << hexBytes(rep.payload.data(), rep.payload.size()) << "\""
            << ",\"io\":";
        writeIoLogJson(oss, bus.ioLog);
        oss << "}";
        return oss.str();
    }
    return "{\"err\":\"unknown_sio_sbrmi_op\"}";
}

static std::string handleSioPeci(const std::vector<std::string> &toks) {
    // SIO_PECI <op> ...
    if (toks.size() < 2u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    MockSioTransport sio;
    MockEcTransport ec;
    MockClock clk;
    R84SioPeciTransport peci(sio, &ec, clk);
    std::ostringstream oss;

    if (op == "stop_ec") {
        const int rc = peci.stopEcPeci();
        oss << "{\"ok\":true,\"error\":" << rc << ",\"ec\":";
        writeEcLogJson(oss, ec.log);
        oss << "}";
        return oss.str();
    }
    if (op == "en_vtemp" && toks.size() >= 3u) {
        sio.hwm[std::make_pair(static_cast<std::uint8_t>(7u), static_cast<std::uint8_t>(0x04u))] =
            static_cast<std::uint8_t>(parseU64(toks[2]) & 0xFFu);
        const int rc = peci.enableVirtualTemp();
        oss << "{\"ok\":true,\"error\":" << rc
            << ",\"reg04\":" << static_cast<unsigned>(sio.hwm[std::make_pair(static_cast<std::uint8_t>(7u), static_cast<std::uint8_t>(0x04u))])
            << ",\"hwm\":";
        writeHwmLogJson(oss, sio.hwmLog);
        oss << "}";
        return oss.str();
    }
    if (op == "get_temp" && toks.size() >= 6u) {
        // SIO_PECI get_temp <addr> <tjmax> <lo31> <hi32>
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(toks[2]) & 0xFFu);
        sio.hwm[std::make_pair(static_cast<std::uint8_t>(7u), static_cast<std::uint8_t>(0x09u))] =
            static_cast<std::uint8_t>(parseU64(toks[3]) & 0xFFu);
        sio.hwm[std::make_pair(static_cast<std::uint8_t>(7u), static_cast<std::uint8_t>(0x31u))] =
            static_cast<std::uint8_t>(parseU64(toks[4]) & 0xFFu);
        sio.hwm[std::make_pair(static_cast<std::uint8_t>(7u), static_cast<std::uint8_t>(0x32u))] =
            static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        int tempC = 0;
        const int rc = peci.getTempC(addr, tempC);
        oss << "{\"ok\":true,\"error\":" << rc << ",\"temp_c\":" << tempC << ",\"hwm\":";
        writeHwmLogJson(oss, sio.hwmLog);
        oss << "}";
        return oss.str();
    }
    if (op == "custom_read" && toks.size() >= 8u) {
        // SIO_PECI custom_read <addr> <cmd> <wr_hex> <rdlen> <cc> <rd8_hex>
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(toks[2]) & 0xFFu);
        const std::uint8_t cmd = static_cast<std::uint8_t>(parseU64(toks[3]) & 0xFFu);
        const std::vector<std::uint8_t> wrData = parseHexBytes(toks[4]);
        const std::uint8_t rdLen = static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        sio.hwm[std::make_pair(static_cast<std::uint8_t>(7u), static_cast<std::uint8_t>(0x2Au))] =
            static_cast<std::uint8_t>(parseU64(toks[6]) & 0xFFu);
        const std::vector<std::uint8_t> rd8 = parseHexBytes(toks[7]);
        for (std::size_t i = 0; i < 8u && i < rd8.size(); ++i) {
            sio.hwm[std::make_pair(static_cast<std::uint8_t>(7u), static_cast<std::uint8_t>(0x2Bu + i))] = rd8[i];
        }
        const R84PeciReply rep = peci.customRead(addr, cmd, wrData, rdLen);
        oss << "{\"ok\":true,\"error\":" << rep.error
            << ",\"cc\":" << static_cast<unsigned>(rep.completionCode)
            << ",\"eax\":" << rep.eax
            << ",\"edx\":" << rep.edx
            << ",\"hwm\":";
        writeHwmLogJson(oss, sio.hwmLog);
        oss << "}";
        return oss.str();
    }
    if (op == "custom_write" && toks.size() >= 6u) {
        // SIO_PECI custom_write <addr> <cmd> <wr_hex> <cc>
        const std::uint8_t addr = static_cast<std::uint8_t>(parseU64(toks[2]) & 0xFFu);
        const std::uint8_t cmd = static_cast<std::uint8_t>(parseU64(toks[3]) & 0xFFu);
        const std::vector<std::uint8_t> wrData = parseHexBytes(toks[4]);
        sio.hwm[std::make_pair(static_cast<std::uint8_t>(7u), static_cast<std::uint8_t>(0x2Au))] =
            static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        const R84PeciReply rep = peci.customWrite(addr, cmd, wrData);
        oss << "{\"ok\":true,\"error\":" << rep.error
            << ",\"cc\":" << static_cast<unsigned>(rep.completionCode)
            << ",\"hwm\":";
        writeHwmLogJson(oss, sio.hwmLog);
        oss << "}";
        return oss.str();
    }
    if (op == "fcs" && toks.size() >= 3u) {
        sio.hwm[std::make_pair(static_cast<std::uint8_t>(7u), static_cast<std::uint8_t>(0x25u))] =
            static_cast<std::uint8_t>(parseU64(toks[2]) & 0xFFu);
        std::uint8_t fcs = 0u;
        const int rc = peci.readFcsStatus(fcs);
        oss << "{\"ok\":true,\"error\":" << rc << ",\"fcs\":" << static_cast<unsigned>(fcs) << ",\"hwm\":";
        writeHwmLogJson(oss, sio.hwmLog);
        oss << "}";
        return oss.str();
    }
    return "{\"err\":\"unknown_sio_peci_op\"}";
}

static std::string handleEcLlComet(const std::vector<std::string> &toks) {
    // EC_LL_COMET <vrm_code> <ec_f1> <vrm_rd_ll>
    if (toks.size() < 4u) return "{\"err\":\"bad_args\"}";
    const int code = static_cast<int>(parseI64(toks[1]));
    const std::uint8_t f1 = static_cast<std::uint8_t>(parseU64(toks[2]) & 0xFFu);
    const int rdLl = static_cast<int>(parseI64(toks[3]));
    const double mohm = r84ReadEcLlCometi(code, f1, rdLl);
    std::ostringstream oss;
    oss << std::setprecision(17)
        << "{\"ok\":true,\"mohm\":" << mohm
        << ",\"f64_hex\":\"" << hexU64(f64ToBits(mohm)) << "\"}";
    return oss.str();
}

static std::string handleUsbOsc2(const std::vector<std::string> &toks) {
    // USBOSC2 prescaler <rate_f64_hex> | USBOSC2 adc12 <raw16>
    if (toks.size() < 3u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    std::ostringstream oss;
    oss << std::setprecision(17);
    if (op == "prescaler") {
        const double rate = bitsToF64(parseU64(toks[2]));
        const std::uint32_t presc = R84UsbOscController::prescalerForSampleRate(rate);
        const std::array<std::uint8_t, 7> pkt = R84UsbOscController::buildPrescalerPacket(rate);
        oss << "{\"ok\":true,\"prescaler\":" << presc
            << ",\"pkt\":\"" << hexBytes(pkt.data(), pkt.size()) << "\"}";
        return oss.str();
    }
    if (op == "adc12") {
        const std::uint16_t raw = static_cast<std::uint16_t>(parseU64(toks[2]) & 0xFFFFu);
        const double mv = R84UsbOscController::rawAdc12ToMv(raw);
        oss << "{\"ok\":true,\"mv\":" << mv
            << ",\"f64_hex\":\"" << hexU64(f64ToBits(mv)) << "\"}";
        return oss.str();
    }
    return "{\"err\":\"unknown_usbosc2_op\"}";
}

static std::string handleClkgen9595(const std::vector<std::string> &toks) {
    // CLKGEN9595 <op> <mode:safe|replay> <seed> [arg...]
    if (toks.size() < 4u) return "{\"err\":\"bad_args\"}";
    const std::string &op = toks[1];
    const s02a::S02aExecMode mode = (toks[2] == "replay")
        ? s02a::S02aExecMode::FaithfulElfReplay
        : s02a::S02aExecMode::SafeHardwareWrite;
    const std::string &seed = toks[3];

    MockSmbusTransport smb;
    smb.clkgen9595Backing = true;
    parseKvSmbSeed(seed, smb, 0xD2u);

    std::ostringstream oss;
    oss << std::setprecision(17);

    if (op == "prologue") {
        const s02a::S02aStatus st = s02a::Clkgen9595::prologue(smb);
        oss << "{\"ok\":true,\"error\":" << st.error << ",\"smb\":";
        writeSmbLogJson(oss, smb.log);
        oss << "}";
        return oss.str();
    }
    if (op == "rdbyte" && toks.size() >= 5u) {
        const std::uint16_t reg = static_cast<std::uint16_t>(parseU64(toks[4]) & 0xFFFFu);
        std::uint8_t out = 0u;
        const s02a::S02aStatus st = s02a::Clkgen9595::readByte(smb, reg, out);
        oss << "{\"ok\":true,\"error\":" << st.error << ",\"val\":" << static_cast<unsigned>(out) << ",\"smb\":";
        writeSmbLogJson(oss, smb.log);
        oss << "}";
        return oss.str();
    }
    if (op == "wrbyte" && toks.size() >= 6u) {
        const std::uint16_t reg = static_cast<std::uint16_t>(parseU64(toks[4]) & 0xFFFFu);
        const std::uint8_t val = static_cast<std::uint8_t>(parseU64(toks[5]) & 0xFFu);
        const s02a::S02aStatus st = s02a::Clkgen9595::writeByte(smb, reg, val);
        oss << "{\"ok\":true,\"error\":" << st.error << ",\"smb\":";
        writeSmbLogJson(oss, smb.log);
        oss << "}";
        return oss.str();
    }
    if (op == "get_freq" && toks.size() >= 5u) {
        const bool isCpu = (parseU64(toks[4]) != 0u);
        float mhz = 0.0f;
        const s02a::S02aStatus st = s02a::Clkgen9595::getFreqMhz(smb, isCpu, mhz);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"mhz\":" << static_cast<double>(mhz)
            << ",\"f32_hex\":\"" << hexU32(f32ToBits(mhz)) << "\""
            << ",\"smb\":";
        writeSmbLogJson(oss, smb.log);
        oss << "}";
        return oss.str();
    }
    if (op == "update_fodiv" && toks.size() >= 5u) {
        const float targetMhz = bitsToF32(static_cast<std::uint32_t>(parseU64(toks[4]) & 0xFFFFFFFFu));
        const s02a::S02aStatus st = s02a::Clkgen9595::updateFodiv(smb, targetMhz, mode);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"b1e\":" << static_cast<unsigned>(smb.clkgenRegs[0x001Eu])
            << ",\"b1d\":" << static_cast<unsigned>(smb.clkgenRegs[0x001Du])
            << ",\"b1c\":" << static_cast<unsigned>(smb.clkgenRegs[0x001Cu])
            << ",\"b1b\":" << static_cast<unsigned>(smb.clkgenRegs[0x001Bu])
            << ",\"smb\":";
        writeSmbLogJson(oss, smb.log);
        oss << "}";
        return oss.str();
    }
    if (op == "get_button_step") {
        double ppm = 0.0;
        const s02a::S02aStatus st = s02a::Clkgen9595::getButtonStepPpm(smb, ppm);
        const float ppmF32 = static_cast<float>(ppm);
        oss << "{\"ok\":true,\"error\":" << st.error
            << ",\"ppm\":" << ppm
            << ",\"f64_hex\":\"" << hexU64(f64ToBits(ppm)) << "\""
            << ",\"f32_hex\":\"" << hexU32(f32ToBits(ppmF32)) << "\""
            << ",\"smb\":";
        writeSmbLogJson(oss, smb.log);
        oss << "}";
        return oss.str();
    }
    return "{\"err\":\"unknown_clkgen9595_op\"}";
}

} // namespace

int main() {
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);

    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;

        std::istringstream iss(line);
        std::vector<std::string> toks;
        std::string tok;
        while (iss >> tok) toks.push_back(tok);
        if (toks.empty()) continue;

        const std::string &cmd = toks[0];
        if (cmd == "QUIT") {
            std::cout << "{\"ok\":true,\"bye\":true}\n" << std::flush;
            break;
        }
        if (cmd == "PING") {
            std::cout << "{\"ok\":true,\"oracle\":\"r10_oracle_board\"}\n" << std::flush;
            continue;
        }

        std::string reply;
        if (cmd == "VRM3701") reply = handleVrm3701(toks);
        else if (cmd == "VRM2825") reply = handleVrm2825(toks);
        else if (cmd == "VRM2901") reply = handleVrm2901(toks);
        else if (cmd == "VRM2940") reply = handleVrm2940(toks);
        else if (cmd == "VRM132") reply = handleVrm132(toks);
        else if (cmd == "VRM192C") reply = handleVrm192c(toks);
        else if (cmd == "FAN_CTL") reply = handleFanCtl(toks);
        else if (cmd == "VCLAMP") reply = handleVClamp(toks);
        else if (cmd == "SIO_SMB") reply = handleSioSmb(toks);
        else if (cmd == "SIO_SBRMI") reply = handleSioSbRmi(toks);
        else if (cmd == "SIO_PECI") reply = handleSioPeci(toks);
        else if (cmd == "EC_LL_COMET") reply = handleEcLlComet(toks);
        else if (cmd == "USBOSC2") reply = handleUsbOsc2(toks);
        else if (cmd == "CLKGEN9595") reply = handleClkgen9595(toks);
        else reply = "{\"err\":\"unknown_cmd\"}";

        std::cout << reply << "\n" << std::flush;
    }
    return 0;
}
