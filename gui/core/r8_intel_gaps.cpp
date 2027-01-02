// SPDX-License-Identifier: GPL-2.0-only
#include "r8_intel_gaps.h"

#include "board_ec.h"
#include "board_qt_integer.h"
#include "board_qt_number.h"
#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace octool { namespace core {

namespace {

// ---------------------------------------------------------------------------
// Strict C++11 numeric & bitfield helpers
// ---------------------------------------------------------------------------

inline std::uint32_t extractBits(std::uint32_t dword, unsigned lo, unsigned hi) {
    const unsigned width = hi - lo + 1u;
    if (width >= 32u) return dword >> lo;
    return (dword >> lo) & ((1u << width) - 1u);
}

inline std::uint32_t insertBits(std::uint32_t dword, unsigned lo, unsigned hi, std::uint32_t val) {
    const unsigned width = hi - lo + 1u;
    const std::uint32_t mask = (width >= 32u) ? 0xffffffffu : (((1u << width) - 1u) << lo);
    return (dword & ~mask) | ((val << lo) & mask);
}

bool parseStrictUInt32(const std::string &text, std::uint32_t &out) {
    out = 0;
    std::size_t pos = skipBoardQtSpace(text, 0);
    if (pos < text.size() && text[pos] == '+') ++pos;
    const std::size_t firstDigit = pos;
    std::uint64_t val = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        val = val * 10u + static_cast<std::uint64_t>(text[pos++] - '0');
        if (val > std::numeric_limits<std::uint32_t>::max()) return false;
    }
    if (pos == firstDigit || skipBoardQtSpace(text, pos) != text.size()) return false;
    out = static_cast<std::uint32_t>(val);
    return true;
}

bool parseStrictInt32(const std::string &text, std::int32_t &out) {
    out = 0;
    std::size_t pos = skipBoardQtSpace(text, 0);
    bool neg = false;
    if (pos < text.size() && text[pos] == '+') ++pos;
    else if (pos < text.size() && text[pos] == '-') { neg = true; ++pos; }
    const std::size_t firstDigit = pos;
    const std::uint64_t limit = neg ? UINT64_C(2147483648) : UINT64_C(2147483647);
    std::uint64_t val = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        val = val * 10u + static_cast<std::uint64_t>(text[pos++] - '0');
        if (val > limit) return false;
    }
    if (pos == firstDigit || skipBoardQtSpace(text, pos) != text.size()) return false;
    if (neg) {
        out = (val == UINT64_C(2147483648)) ? std::numeric_limits<std::int32_t>::min()
                                            : -static_cast<std::int32_t>(val);
    } else {
        out = static_cast<std::int32_t>(val);
    }
    return true;
}

bool parseStrictDouble(const std::string &text, double &out) {
    out = 0.0;
    std::size_t pos = skipBoardQtSpace(text, 0);
    if (pos >= text.size()) return false;
    std::size_t end = text.size();
    while (end > pos) {
        const std::size_t next = skipBoardQtSpace(text, end - 1);
        if (next == end) --end;
        else break;
    }
    const std::string trimmed = text.substr(pos, end - pos);
    if (trimmed.empty()) return false;
    std::istringstream in(trimmed);
    in.imbue(std::locale::classic());
    double v = 0.0;
    if (!(in >> v)) return false;
    if (in.rdbuf()->sgetc() != std::char_traits<char>::eof()) return false;
    if (!std::isfinite(v)) return false;
    out = v;
    return true;
}

std::string hexByte(std::uint8_t b) {
    static const char d[] = "0123456789abcdef";
    std::string s(2, '0');
    s[0] = d[(b >> 4) & 0xfu];
    s[1] = d[b & 0xfu];
    return s;
}

std::string hexU32(std::uint32_t v) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << "0x" << std::hex << std::setfill('0') << std::setw(8) << v;
    return os.str();
}

// ---------------------------------------------------------------------------
// OCMB (MSR 0x150) & MCHBAR helpers over R8LowLevelBus
// ---------------------------------------------------------------------------

int ocmbPollBusyClear(R8LowLevelBus &bus, unsigned cpu, unsigned maxPolls,
                      std::uint32_t &outEax, std::uint32_t &outEdx) {
    outEax = 0;
    outEdx = 0;
    const unsigned limit = maxPolls == 0 ? 1u : maxPolls;
    for (unsigned i = 0; i < limit; ++i) {
        std::uint64_t val = 0;
        const int rc = bus.msrRead(cpu, 0x150u, val);
        if (rc != 0) return rc;
        const auto lo = static_cast<std::uint32_t>(val & 0xffffffffu);
        const auto hi = static_cast<std::uint32_t>((val >> 32) & 0xffffffffu);
        if ((hi & 0x80000000u) == 0u) {
            outEax = lo;
            outEdx = hi;
            return 0;
        }
    }
    return -ETIMEDOUT;
}

int ocmbTransact(R8LowLevelBus &bus, unsigned cpu, std::uint32_t inEax, std::uint32_t inEdx,
                 bool useFixedSleepInsteadOfPoll, unsigned maxPolls,
                 std::uint32_t &outEax, std::uint32_t &outEdx) {
    outEax = 0;
    outEdx = 0;
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    const std::uint64_t packed = (static_cast<std::uint64_t>(inEdx) << 32) |
                                 static_cast<std::uint64_t>(inEax);
    int rc = bus.msrWrite(cpu, 0x150u, packed);
    if (rc != 0) return rc;
    if (useFixedSleepInsteadOfPoll) {
        rc = bus.clock().delayUs(1000u);
        if (rc != 0) return rc;
        std::uint64_t val = 0;
        rc = bus.msrRead(cpu, 0x150u, val);
        if (rc != 0) return rc;
        outEax = static_cast<std::uint32_t>(val & 0xffffffffu);
        outEdx = static_cast<std::uint32_t>((val >> 32) & 0xffffffffu);
        return 0;
    }
    return ocmbPollBusyClear(bus, cpu, maxPolls, outEax, outEdx);
}

int ocmbWriteNoRead(R8LowLevelBus &bus, unsigned cpu, std::uint32_t inEax, std::uint32_t inEdx) {
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    const std::uint64_t packed = (static_cast<std::uint64_t>(inEdx) << 32) |
                                 static_cast<std::uint64_t>(inEax);
    return bus.msrWrite(cpu, 0x150u, packed);
}

int ocmbRmwBit(R8LowLevelBus &bus, unsigned cpu, std::uint32_t readCmd, std::uint32_t writeCmd,
               std::uint32_t bitMask, bool setBit, bool sleepAfterRead, unsigned maxPolls) {
    std::uint32_t eax = 0, edx = 0;
    int rc = ocmbTransact(bus, cpu, 0u, 0x80000000u | readCmd, sleepAfterRead, maxPolls, eax, edx);
    if (rc != 0) return rc;
    if (setBit) eax |= bitMask;
    else eax &= ~bitMask;
    rc = ocmbWriteNoRead(bus, cpu, eax, 0x80000000u | writeCmd);
    if (rc != 0) return rc;
    if (sleepAfterRead) {
        rc = bus.clock().delayUs(1000u);
    }
    return rc;
}

int resolveHostBridgeMchbar(R8LowLevelBus &bus, bool includeNvlHighDword,
                            R8IntelExecutionMode mode, std::uint64_t &mchbarOut) {
    mchbarOut = 0xfed10000ULL;
    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) return cpuRc;
    std::uint32_t reg48 = 0;
    int rc = bus.pciRead(0, 0, 0, 0x48u, 4, reg48);
    if (rc != 0) return rc;
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        mchbarOut = static_cast<std::uint64_t>(reg48 & ~1u);
    } else {
        mchbarOut = static_cast<std::uint64_t>(reg48 - 1u);
    }
    if (includeNvlHighDword) {
        std::uint32_t reg4c = 0;
        rc = bus.pciRead(0, 0, 0, 0x4cu, 4, reg4c);
        if (rc != 0) return rc;
        mchbarOut |= (static_cast<std::uint64_t>(reg4c) << 32);
    }
    return 0;
}

int decodeClockgenFd(R8EcTransport &ec, std::uint8_t cmd, double &freqOut) {
    freqOut = 0.0;
    std::uint8_t buf[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const int rc = ec.readEcI2c(0xd2u, cmd, buf, 8u);
    if (rc != 0) return rc;
    const std::uint32_t intPart = static_cast<std::uint32_t>(buf[0]);
    const std::uint32_t frac = static_cast<std::uint32_t>(buf[4]) |
                               (static_cast<std::uint32_t>(buf[5]) << 8) |
                               (static_cast<std::uint32_t>(buf[6]) << 16) |
                               (static_cast<std::uint32_t>(buf[7]) << 24);
    const double div = static_cast<double>(intPart) + static_cast<double>(frac) / 268435456.0;
    if (div <= 0.0) {
        freqOut = 0.0;
        return 0;
    }
    freqOut = 10000.0 / div;
    return 0;
}

int writeClockgenFd(R8EcTransport &ec, R8SmbusI2cTransport &smbus,
                    std::uint8_t cmd, double freqMhz) {
    if (!(freqMhz > 0.0) || !std::isfinite(freqMhz)) return -EINVAL;
    int rc = smbus.writeByte(0xd2u, 0xfdu, 0x01u);
    if (rc != 0) return rc;
    const double div = 10000.0 / freqMhz;
    const int intPart = static_cast<int>(div);
    const double fracFloat = (div - static_cast<double>(intPart)) * 268435456.0;
    const auto frac = static_cast<std::uint64_t>(fracFloat < 0.0 ? 0.0 : fracFloat);
    std::uint8_t payload[8] = {
        static_cast<std::uint8_t>(intPart & 0xff),
        0u, 0u, 0u,
        static_cast<std::uint8_t>(frac & 0xffu),
        static_cast<std::uint8_t>((frac >> 8) & 0xffu),
        static_cast<std::uint8_t>((frac >> 16) & 0xffu),
        static_cast<std::uint8_t>((frac >> 24) & 0xffu)
    };
    return ec.writeEcI2c(0xd2u, cmd, payload, 8u);
}

// ---------------------------------------------------------------------------
// CSV helpers for adl_timings (mem_profile.sav) & intel_ctl (profile.pro)
// ---------------------------------------------------------------------------

std::vector<std::vector<double>> parseCsvRows(const std::string &csv, bool &parseOk) {
    parseOk = true;
    std::vector<std::vector<double>> rows;
    std::istringstream stream(csv);
    stream.imbue(std::locale::classic());
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::vector<double> row;
        std::size_t start = 0;
        while (start < line.size()) {
            const std::size_t comma = line.find(',', start);
            const std::string token = (comma == std::string::npos)
                                          ? line.substr(start)
                                          : line.substr(start, comma - start);
            if (!token.empty()) {
                double v = 0.0;
                if (!parseStrictDouble(token, v)) {
                    parseOk = false;
                    return rows;
                }
                row.push_back(v);
            }
            if (comma == std::string::npos) break;
            start = comma + 1u;
        }
        rows.push_back(row);
    }
    return rows;
}

// ---------------------------------------------------------------------------
// W790 internal VRM helpers
// ---------------------------------------------------------------------------

struct W790EcSpec {
    const char *control;
    const char *labelControl;
    const char *name;
    int baseMv;
    std::uint32_t flipThresholdMv; // >= this flips bit 7 sign!
    std::uint8_t command;
};

const std::array<W790EcSpec, 3> kW790EcSpecs{{
    {"lineEdit_6", "label_13", "PCH_V082", 820,  2100u, 0x01u},
    {"lineEdit_7", "label_14", "PCH_V105", 1050, 2330u, 0x02u},
    {"lineEdit_8", "label_16", "VNN Main", 1020, 2300u, 0x03u}
}};

int w790WriteVrmBlockRail(R8EcTransport &ec, R8SmbusI2cTransport &smbus,
                          std::uint8_t addr, std::uint8_t page,
                          int baseMv, int stepMv, std::uint32_t u,
                          R8IntelExecutionMode mode,
                          int &resumeErrorOut, bool &ecLeakedOut,
                          std::vector<std::string> &wireLog) {
    const std::int32_t diff = static_cast<std::int32_t>(u) - static_cast<std::int32_t>(baseMv);
    const std::int32_t code = diff / stepMv + 1;
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        if (code < 0 || code > 255) return -EINVAL;
        R8EcArbitrationGuard guard(&ec, &resumeErrorOut);
        if (guard.acquireError() != 0) return guard.acquireError();
        int rc = smbus.writeByte(addr, 0x00u, page);
        if (rc != 0) return rc;
        const std::uint8_t cmd = 0xcdu;
        std::uint8_t payload[4] = {1u, 0u, 0u, 0u};
        if (code != 0) {
            payload[2] = static_cast<std::uint8_t>(code & 0xff);
            payload[3] = 0x20u;
        }
        rc = smbus.writeBlock(addr, &cmd, 1u, payload, 4u);
        if (rc != 0) return rc;
        wireLog.push_back("vrm_wr addr=0x" + hexByte(addr) + " p=" + std::to_string(page) +
                          " code=" + std::to_string(code));
        const int rel = guard.release();
        if (rel != 0) ecLeakedOut = true;
        return rel;
    }

    // FaithfulElfReplay: ignores void return codes; no clamp on code.
    (void)ec.stopEc();
    (void)smbus.writeByte(addr, 0x00u, page);
    const std::uint8_t cmd = 0xcdu;
    std::uint8_t payload[4] = {1u, 0u, 0u, 0u};
    if (code != 0) {
        payload[2] = static_cast<std::uint8_t>(static_cast<std::uint32_t>(code) & 0xffu);
        payload[3] = 0x20u;
    }
    (void)smbus.writeBlock(addr, &cmd, 1u, payload, 4u);
    wireLog.push_back("vrm_wr addr=0x" + hexByte(addr) + " p=" + std::to_string(page) +
                      " code=" + std::to_string(static_cast<std::uint32_t>(code) & 0xffu));
    (void)ec.startEc();
    return 0;
}

int w790ReadVrmBlockVoltage(R8EcTransport &ec, R8SmbusI2cTransport &smbus,
                            std::uint8_t addr, std::uint8_t page,
                            int baseMv, int stepMv,
                            R8IntelExecutionMode mode,
                            int &mvOut, int &resumeErrorOut, bool &ecLeakedOut) {
    mvOut = 0;
    const std::uint8_t cmd = 0xcdu;
    const std::uint8_t query[4] = {0u, 0u, 0u, 0x20u};
    std::uint8_t reply[4] = {0u, 0u, 0u, 0u};
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        R8EcArbitrationGuard guard(&ec, &resumeErrorOut);
        if (guard.acquireError() != 0) return guard.acquireError();
        int rc = smbus.writeByte(addr, 0x00u, page);
        if (rc != 0) return rc;
        rc = smbus.writeBlock(addr, &cmd, 1u, query, 4u);
        if (rc != 0) return rc;
        rc = smbus.readBlock(addr, &cmd, 1u, reply, 4u);
        if (rc != 0) return rc;
        const unsigned code = static_cast<unsigned>(reply[2]) |
                              ((static_cast<unsigned>(reply[3]) & 0x0fu) << 8);
        mvOut = (code == 0u) ? 0 : (baseMv + static_cast<int>(code - 1u) * stepMv);
        const int rel = guard.release();
        if (rel != 0) ecLeakedOut = true;
        return rel;
    }

    // FaithfulElfReplay: if readBlock returns short (<4B -> non-zero error),
    // emulates std::vector::at(3) throwing std::out_of_range BEFORE startEc()!
    (void)ec.stopEc();
    (void)smbus.writeByte(addr, 0x00u, page);
    (void)smbus.writeBlock(addr, &cmd, 1u, query, 4u);
    const int rc = smbus.readBlock(addr, &cmd, 1u, reply, 4u);
    if (rc != 0) {
        ecLeakedOut = true; // startEc() skipped on unwind!
        return rc;
    }
    const unsigned code = static_cast<unsigned>(reply[2]) |
                          ((static_cast<unsigned>(reply[3]) & 0x0fu) << 8);
    mvOut = (code == 0u) ? 0 : (baseMv + static_cast<int>(code - 1u) * stepMv);
    (void)ec.startEc();
    return 0;
}

int w790ReadVrm1310Voltage(R8EcTransport &ec, R8SmbusI2cTransport &smbus,
                           R8IntelExecutionMode mode,
                           int &mvOut, int &resumeErrorOut, bool &ecLeakedOut) {
    mvOut = 0;
    std::uint16_t word = 0;
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        R8EcArbitrationGuard guard(&ec, &resumeErrorOut);
        if (guard.acquireError() != 0) return guard.acquireError();
        int rc = smbus.writeByte(0xc4u, 0x00u, 0x20u);
        if (rc != 0) return rc;
        rc = smbus.readWord(0xc4u, 0x4cu, word);
        if (rc != 0) return rc;
        mvOut = 1100 + static_cast<int>((static_cast<unsigned>(word >> 6) * 5u) / 4u);
        const int rel = guard.release();
        if (rel != 0) ecLeakedOut = true;
        return rel;
    }
    (void)ec.stopEc();
    (void)smbus.writeByte(0xc4u, 0x00u, 0x20u);
    const int rc = smbus.readWord(0xc4u, 0x4cu, word);
    if (rc != 0) {
        ecLeakedOut = true;
        return rc;
    }
    mvOut = 1100 + static_cast<int>((static_cast<unsigned>(word >> 6) * 5u) / 4u);
    (void)ec.startEc();
    return 0;
}

int w790WriteVrm1310Step(R8EcTransport &ec, R8SmbusI2cTransport &smbus,
                         std::int32_t stepMv, R8IntelExecutionMode mode,
                         int &resumeErrorOut, bool &ecLeakedOut) {
    const std::int32_t code = ((stepMv - 1100) * 4) / 5;
    const auto word = static_cast<std::uint16_t>((static_cast<std::uint32_t>(code) & 0x3ffu) << 6);
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        R8EcArbitrationGuard guard(&ec, &resumeErrorOut);
        if (guard.acquireError() != 0) return guard.acquireError();
        int rc = smbus.writeByte(0xc4u, 0x00u, 0x20u);
        if (rc != 0) return rc;
        rc = smbus.writeWord(0xc4u, 0x48u, 0x0fc4u);
        if (rc != 0) return rc;
        rc = smbus.writeByte(0xc4u, 0x00u, 0x2fu);
        if (rc != 0) return rc;
        std::uint16_t flags = 0;
        rc = smbus.readWord(0xc4u, 0x50u, flags);
        if (rc != 0) return rc;
        rc = smbus.writeWord(0xc4u, 0x50u, static_cast<std::uint16_t>((flags & 0xff3fu) | 0x40u));
        if (rc != 0) return rc;
        rc = smbus.writeByte(0xc4u, 0x00u, 0x20u);
        if (rc != 0) return rc;
        rc = smbus.writeWord(0xc4u, 0x4cu, word);
        if (rc != 0) return rc;
        const int rel = guard.release();
        if (rel != 0) ecLeakedOut = true;
        return rel;
    }
    (void)ec.stopEc();
    (void)smbus.writeByte(0xc4u, 0x00u, 0x20u);
    (void)smbus.writeWord(0xc4u, 0x48u, 0x0fc4u);
    (void)smbus.writeByte(0xc4u, 0x00u, 0x2fu);
    std::uint16_t flags = 0;
    (void)smbus.readWord(0xc4u, 0x50u, flags);
    (void)smbus.writeWord(0xc4u, 0x50u, static_cast<std::uint16_t>((flags & 0xff3fu) | 0x40u));
    (void)smbus.writeByte(0xc4u, 0x00u, 0x20u);
    (void)smbus.writeWord(0xc4u, 0x4cu, word);
    (void)ec.startEc();
    return 0;
}

int w790ReadVrmWordReg(R8EcTransport &ec, R8SmbusI2cTransport &smbus,
                       std::uint8_t addr, std::uint8_t page, std::uint8_t reg,
                       R8IntelExecutionMode mode,
                       int &valOut, int &resumeErrorOut, bool &ecLeakedOut) {
    valOut = 0;
    std::uint16_t word = 0;
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        R8EcArbitrationGuard guard(&ec, &resumeErrorOut);
        if (guard.acquireError() != 0) return guard.acquireError();
        int rc = smbus.writeByte(addr, 0x00u, page);
        if (rc != 0) return rc;
        rc = smbus.readWord(addr, reg, word);
        if (rc != 0) return rc;
        valOut = static_cast<int>(word);
        const int rel = guard.release();
        if (rel != 0) ecLeakedOut = true;
        return rel;
    }
    (void)ec.stopEc();
    (void)smbus.writeByte(addr, 0x00u, page);
    const int rc = smbus.readWord(addr, reg, word);
    if (rc != 0) {
        ecLeakedOut = true;
        return rc;
    }
    valOut = static_cast<int>(word);
    (void)ec.startEc();
    return 0;
}

// ---------------------------------------------------------------------------
// W890 internal VRM helpers
// ---------------------------------------------------------------------------

int w890WriteVrmReg(R8EcTransport &ec, R8SmbusI2cTransport &smbus,
                    std::uint8_t addr, std::uint8_t page, std::uint8_t reg,
                    std::uint16_t val, R8IntelExecutionMode mode,
                    int &resumeErrorOut, bool &ecLeakedOut) {
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        R8EcArbitrationGuard guard(&ec, &resumeErrorOut);
        if (guard.acquireError() != 0) return guard.acquireError();
        int rc = smbus.writeByte(addr, 0x00u, page);
        if (rc != 0) return rc;
        rc = smbus.writeWord(addr, reg, val);
        if (rc != 0) return rc;
        const int rel = guard.release();
        if (rel != 0) ecLeakedOut = true;
        return rel;
    }
    (void)ec.stopEc();
    (void)smbus.writeByte(addr, 0x00u, page);
    (void)smbus.writeWord(addr, reg, val);
    (void)ec.startEc();
    return 0;
}

int w890ReadVrmReg(R8EcTransport &ec, R8SmbusI2cTransport &smbus,
                   std::uint8_t addr, std::uint8_t page, std::uint8_t reg,
                   R8IntelExecutionMode mode,
                   int &valOut, int &resumeErrorOut, bool &ecLeakedOut) {
    return w790ReadVrmWordReg(ec, smbus, addr, page, reg, mode, valOut, resumeErrorOut, ecLeakedOut);
}

// ---------------------------------------------------------------------------
// Offline Capture JSON Decoders for board_panel_registry.h
// ---------------------------------------------------------------------------

using capture_json::Json;
using capture_json::check;

R8IntelExecutionMode parseCaptureMode(const Json &inputs) {
    if (!inputs.has("mode")) return R8IntelExecutionMode::FaithfulElfReplay;
    const auto &m = inputs.at("mode");
    check(m.kind == Json::String, "Expected mode string");
    if (m.text == "safe") return R8IntelExecutionMode::SafeHardwareWrite;
    check(m.text == "replay", "Unknown execution mode (expected replay or safe)");
    return R8IntelExecutionMode::FaithfulElfReplay;
}

void decodeR8W790FirstApplyCapture(const Json &inputs, BoardPanelResult &result,
                                   const std::map<std::string, std::string> *overrides) {
    check(result.board == "w790" && result.pciVendor == 0x8086, "Expected Intel W790 capture");
    const auto mode = parseCaptureMode(inputs);
    result.panel = "w790_mb";
    const auto &editsJson = inputs.at("edits");
    check(editsJson.kind == Json::Object, "Expected W790 edits object");
    static const char *const kEdits[8] = {
        "lineEdit", "lineEdit_2", "lineEdit_3", "lineEdit_4",
        "lineEdit_5", "lineEdit_6", "lineEdit_7", "lineEdit_8"
    };
    static const char *const kNames[8] = {
        "VCore_1.8V_In", "FIVRA_1.8V_In", "FAON_1.0v_In", "EHV_1.8v_In",
        "MC_VCCD", "PCH_V082", "PCH_V105", "VNN Main"
    };
    std::array<std::string, 8> values;
    for (std::size_t i = 0; i < 8u; ++i) {
        if (editsJson.has(kEdits[i])) {
            const auto &v = editsJson.at(kEdits[i]);
            check(v.kind == Json::String, "Expected string edit value");
            values[i] = v.text;
        }
        if (overrides && overrides->count(kEdits[i]) != 0u) {
            values[i] = overrides->at(kEdits[i]);
        }
        result.panelTextEdits.emplace_back(kEdits[i], kNames[i], values[i]);
    }
    for (unsigned i = 0; i < 3u; ++i) {
        const std::string &txt = values[5u + i];
        if (txt.empty()) continue;
        const auto enc = encodeW790BoardEcRail(i, txt, mode);
        result.fields.emplace_back(
            kW790EcSpecs[i].control, kW790EcSpecs[i].name,
            "0x" + hexByte(enc.wireByte),
            enc.error == 0 ? std::to_string(enc.decodedBackMv) : "rejected");
        if (enc.polarityFlipHazard) {
            result.fields.emplace_back(
                std::string(kW790EcSpecs[i].control) + "_hazard",
                "Polarity flip hazard", txt, "sign-bit-flip");
        }
    }
    result.fields.emplace_back("provenance", "Verification provenance", "w790_mb/pushButton",
                               "linux-elf-verified");
    result.detail = "W790 8-rail First Apply offline capture decoded.";
}

void decodeR8W890EcEditsCapture(const Json &inputs, BoardPanelResult &result,
                                const std::map<std::string, std::string> *overrides) {
    check(result.board == "w890" && result.pciVendor == 0x8086, "Expected Intel W890 capture");
    const auto mode = parseCaptureMode(inputs);
    result.panel = "w890_mb";
    const auto &editsJson = inputs.at("edits");
    check(editsJson.kind == Json::Object, "Expected W890 edits object");
    const auto &specs = w890EcRailSpecs();
    for (unsigned i = 0; i < specs.size(); ++i) {
        std::string txt;
        if (editsJson.has(specs[i].control)) {
            const auto &v = editsJson.at(specs[i].control);
            check(v.kind == Json::String, "Expected string W890 edit value");
            txt = v.text;
        }
        if (overrides && overrides->count(specs[i].control) != 0u) {
            txt = overrides->at(specs[i].control);
        }
        result.panelTextEdits.emplace_back(specs[i].control, specs[i].name, txt);
        if (txt.empty()) continue;
        const auto enc = encodeW890BoardEcRail(i, txt, mode);
        result.fields.emplace_back(
            specs[i].control, specs[i].name,
            "0x" + hexByte(enc.smbusAddr) + ":0x" + hexByte(enc.command) + "=0x" + hexByte(enc.wireByte),
            enc.error == 0 ? std::to_string(enc.decodedBackMv) : "rejected");
        if (enc.wrapHazard) {
            result.fields.emplace_back(
                std::string(specs[i].control) + "_wrap",
                "7-bit sign-magnitude wrap hazard", txt, "wrap-hazard");
        }
    }
    result.detail = "W890 5-rail direct EC edits decoded.";
}

void decodeR8W890HiddenClockCapture(const Json &inputs, BoardPanelResult &result,
                                    const std::map<std::string, std::string> *overrides) {
    (void)inputs;
    check(result.board == "w890" && result.pciVendor == 0x8086, "Expected Intel W890 capture");
    check(!overrides, "W890 hidden clock controls are read-only no-ops");
    result.panel = "w890_mb";
    const auto st = queryW890HiddenClockControls();
    for (const auto &ctrl : st.controls) {
        result.fields.emplace_back(ctrl.control, ctrl.partialId, ctrl.slotBehavior, "hidden", ctrl.visible);
    }
    result.detail = "W890 hidden clock controls (d1_5, d1_6, pushButton_7) permanently hidden and no-op.";
}

void decodeR8W890DisOcpCapture(const Json &inputs, BoardPanelResult &result,
                               const std::map<std::string, std::string> *overrides) {
    check(result.board == "w890" && result.pciVendor == 0x8086, "Expected Intel W890 capture");
    check(!overrides, "W890 Dis OCP capture is read-only");
    const auto mode = parseCaptureMode(inputs);
    result.panel = "w890_mb";
    const bool coverP1 = (mode == R8IntelExecutionMode::SafeHardwareWrite) &&
                         (!inputs.has("cover_page1_reg46") ||
                          capture_json::equals(inputs.at("cover_page1_reg46"), Json::Boolean, "true"));
    result.fields.emplace_back("pushButton_3", "Dis OCP target", "vrm192c@0xa0",
                               coverP1 ? "22-step (Page 0 + Page 1 0x46)" : "21-step (Page 0 0x46 only)");
    result.fields.emplace_back("dialog", "Dialog shown", "false", "false");
    result.fields.emplace_back("refresh", "Refresh called", "false", "false");
    result.detail = "W890 Dis OCP (vrm192c@0xa0 disoc/disoc2) capture decoded.";
}

void decodeR8Z790TimingsAdlCapture(const Json &inputs, BoardPanelResult &result,
                                   const std::map<std::string, std::string> *overrides) {
    check(result.board == "z790" && result.pciVendor == 0x8086, "Expected Intel Z790 capture");
    check(!overrides, "Z790 timings_adl report is read-only");
    result.panel = "intel_memtime";
    const auto &valsJson = inputs.at("values");
    check(valsJson.kind == Json::Array && valsJson.items.size() == 109u,
          "Expected exactly 109 timings_adl row values");
    std::vector<std::uint64_t> values(109u, 0u);
    for (std::size_t i = 0; i < 109u; ++i) {
        values[i] = capture_json::uint(valsJson.items[i], 0xffffffffu);
    }
    const bool isDdr5 = !inputs.has("ddr5") ||
                        capture_json::equals(inputs.at("ddr5"), Json::Boolean, "true");
    const std::string text = formatZ790TimingsAdlText(values, isDdr5, "", "", "", "");
    const auto &rows = z790TimingsAdlRows();
    for (std::size_t i = 0; i < rows.size(); ++i) {
        result.fields.emplace_back("row_" + std::to_string(i), rows[i].label,
                                   hexU32(rows[i].bank0Offset), std::to_string(values[i]));
    }
    result.fields.emplace_back("formatted_bytes", "Formatted byte length",
                               std::to_string(text.size()), std::to_string(text.size()));
    result.detail = "Z790 timings_adl 109-row report decoded.";
}

void decodeR8Z790AdlTimingsBoundaryCapture(const Json &inputs, BoardPanelResult &result,
                                          const std::map<std::string, std::string> *overrides) {
    (void)inputs;
    check(result.board == "z790" && result.pciVendor == 0x8086, "Expected Intel Z790 capture");
    check(!overrides, "Z790 adl_timings Windows boundary record is read-only");
    result.panel = "adl_timings";
    const auto boundary = z790AdlTimingsWindowsBoundary();
    const auto proof = z790AdlTimingsDeadNamesProof();
    result.fields.emplace_back("edition", "Provenance edition", boundary.edition, boundary.edition);
    result.fields.emplace_back("windows_pe_formatter_verified", "Windows PE formatter verified",
                               "false", boundary.windowsPeFormatterVerified ? "true" : "false");
    result.fields.emplace_back("tool_exe_present", "Tool.exe binary present",
                               "false", boundary.toolExePresent ? "true" : "false");
    result.fields.emplace_back("dead_stored_names", "Dead write-only names vs descriptors",
                               std::to_string(proof.storedNameCount) + "/" + std::to_string(proof.descriptorCount),
                               "dead-write-only");
    result.detail = "Z790 adl_timings dead-names proof and archived Windows PE boundary decoded.";
}

void decodeR8Z790IntelCtlDomain2Capture(const Json &inputs, BoardPanelResult &result,
                                        const std::map<std::string, std::string> *overrides) {
    check(result.board == "z790" && result.pciVendor == 0x8086, "Expected Intel Z790 capture");
    const auto idx = capture_json::uint(inputs.at("domain_2_index"), 28u);
    std::string valText;
    if (inputs.has("value")) {
        const auto &v = inputs.at("value");
        check(v.kind == Json::String, "Expected domain_2 value string");
        valText = v.text;
    }
    if (overrides && overrides->count("lineEdit_2") != 0u) {
        valText = overrides->at("lineEdit_2");
    }
    result.panel = "intel_ctl";
    const auto &names = z790IntelCtlDomain2Names();
    result.panelTextEdits.emplace_back("lineEdit_2", names[idx], valText);
    result.fields.emplace_back("domain_2_index", "Selected domain_2 index",
                               std::to_string(idx), names[idx]);
    result.fields.emplace_back("lineEdit_75_visible", "Aux core editor visible",
                               idx == 5u ? "true" : "false",
                               z790IntelCtlDomain2ShowsAuxCoreEdit(idx) ? "visible" : "hidden",
                               z790IntelCtlDomain2ShowsAuxCoreEdit(idx));
    result.fields.emplace_back("dialog_shown", "Applied dialog shown",
                               idx == 5u ? "false" : "true",
                               idx == 5u ? "skipped" : "Applied!");
    result.detail = "Z790 intel_ctl domain_2 setting decoded.";
}

} // namespace

// ===========================================================================
// Authoritative 117-Partial Catalog & PanelActionTable Registration
// ===========================================================================

const std::vector<R8IntelPartialItem> &r8IntelPartialCatalog() {
    static const std::vector<R8IntelPartialItem> catalog = []() {
        std::vector<R8IntelPartialItem> out;
        out.reserve(117u);
        const char *kElf = "linux-elf-verified";
        const char *kPeBoundary = "linux-elf-verified;windows-pe-archived-metadata-only";

        // W790 (1 partial)
        out.push_back({"w790_mb/pushButton", "w790", "w790-pushButton", kElf, false});

        // W890 (11 partials)
        out.push_back({"w890_mb/lineEdit_6",  "w890", "w890-board-ec", kElf, false});
        out.push_back({"w890_mb/lineEdit_7",  "w890", "w890-board-ec", kElf, false});
        out.push_back({"w890_mb/lineEdit_8",  "w890", "w890-board-ec", kElf, false});
        out.push_back({"w890_mb/lineEdit_10", "w890", "w890-board-ec", kElf, false});
        out.push_back({"w890_mb/lineEdit_11", "w890", "w890-board-ec", kElf, false});
        out.push_back({"w890_mb/d1_5",         "w890", "w890-hidden-clock", kElf, false});
        out.push_back({"w890_mb/d1_6",         "w890", "w890-hidden-clock", kElf, false});
        out.push_back({"w890_mb/pushButton_7", "w890", "w890-hidden-clock", kElf, false});
        out.push_back({"w890_mb/pushButton",   "w890", "w890-pushButton",   kElf, false});
        out.push_back({"w890_mb/pushButton_2", "w890", "w890-pushButton_2", kElf, false});
        out.push_back({"w890_mb/pushButton_3", "w890", "w890-pushButton_3", kElf, false});

        // Z790 timings_adl (78 partials: 0..8, 10..35, 66..108)
        static const char *const kTimingsIds[78] = {
            "intel_memtime/timings_adl/0",  "intel_memtime/timings_adl/1",
            "intel_memtime/timings_adl/2",  "intel_memtime/timings_adl/3",
            "intel_memtime/timings_adl/4",  "intel_memtime/timings_adl/5",
            "intel_memtime/timings_adl/6",  "intel_memtime/timings_adl/7",
            "intel_memtime/timings_adl/8",  "intel_memtime/timings_adl/10",
            "intel_memtime/timings_adl/11", "intel_memtime/timings_adl/12",
            "intel_memtime/timings_adl/13", "intel_memtime/timings_adl/14",
            "intel_memtime/timings_adl/15", "intel_memtime/timings_adl/16",
            "intel_memtime/timings_adl/17", "intel_memtime/timings_adl/18",
            "intel_memtime/timings_adl/19", "intel_memtime/timings_adl/20",
            "intel_memtime/timings_adl/21", "intel_memtime/timings_adl/22",
            "intel_memtime/timings_adl/23", "intel_memtime/timings_adl/24",
            "intel_memtime/timings_adl/25", "intel_memtime/timings_adl/26",
            "intel_memtime/timings_adl/27", "intel_memtime/timings_adl/28",
            "intel_memtime/timings_adl/29", "intel_memtime/timings_adl/30",
            "intel_memtime/timings_adl/31", "intel_memtime/timings_adl/32",
            "intel_memtime/timings_adl/33", "intel_memtime/timings_adl/34",
            "intel_memtime/timings_adl/35", "intel_memtime/timings_adl/66",
            "intel_memtime/timings_adl/67", "intel_memtime/timings_adl/68",
            "intel_memtime/timings_adl/69", "intel_memtime/timings_adl/70",
            "intel_memtime/timings_adl/71", "intel_memtime/timings_adl/72",
            "intel_memtime/timings_adl/73", "intel_memtime/timings_adl/74",
            "intel_memtime/timings_adl/75", "intel_memtime/timings_adl/76",
            "intel_memtime/timings_adl/77", "intel_memtime/timings_adl/78",
            "intel_memtime/timings_adl/79", "intel_memtime/timings_adl/80",
            "intel_memtime/timings_adl/81", "intel_memtime/timings_adl/82",
            "intel_memtime/timings_adl/83", "intel_memtime/timings_adl/84",
            "intel_memtime/timings_adl/85", "intel_memtime/timings_adl/86",
            "intel_memtime/timings_adl/87", "intel_memtime/timings_adl/88",
            "intel_memtime/timings_adl/89", "intel_memtime/timings_adl/90",
            "intel_memtime/timings_adl/91", "intel_memtime/timings_adl/92",
            "intel_memtime/timings_adl/93", "intel_memtime/timings_adl/94",
            "intel_memtime/timings_adl/95", "intel_memtime/timings_adl/96",
            "intel_memtime/timings_adl/97", "intel_memtime/timings_adl/98",
            "intel_memtime/timings_adl/99", "intel_memtime/timings_adl/100",
            "intel_memtime/timings_adl/101","intel_memtime/timings_adl/102",
            "intel_memtime/timings_adl/103","intel_memtime/timings_adl/104",
            "intel_memtime/timings_adl/105","intel_memtime/timings_adl/106",
            "intel_memtime/timings_adl/107","intel_memtime/timings_adl/108"
        };
        for (const char *id : kTimingsIds) {
            out.push_back({id, "z790", "adl-mmio-unmatched", kElf, false});
        }

        // Z790 adl_timings (2 partials)
        out.push_back({"adl_timings/numeric-editor", "z790", "adl-open", kElf, false});
        out.push_back({"adl_timings/windows-report", "z790", "adl-open", kPeBoundary, false});

        // Z790 intel_ctl clicks (14 partials)
        static const char *const kBtnIds[14] = {
            "intel_ctl/pushButton",    "intel_ctl/pushButton_2",
            "intel_ctl/pushButton_3",  "intel_ctl/pushButton_4",
            "intel_ctl/pushButton_5",  "intel_ctl/pushButton_6",
            "intel_ctl/pushButton_7",  "intel_ctl/pushButton_8",
            "intel_ctl/pushButton_9",  "intel_ctl/pushButton_10",
            "intel_ctl/pushButton_11", "intel_ctl/pushButton_12",
            "intel_ctl/pushButton_13", "intel_ctl/pushButton_14"
        };
        for (const char *id : kBtnIds) {
            out.push_back({id, "z790", "z790-intel-controls-clicks", kElf, false});
        }

        // Z790 intel_ctl domain_2 (11 partials)
        static const char *const kDom2Ids[11] = {
            "intel_ctl/domain_2/0",  "intel_ctl/domain_2/1",
            "intel_ctl/domain_2/2",  "intel_ctl/domain_2/3",
            "intel_ctl/domain_2/4",  "intel_ctl/domain_2/11",
            "intel_ctl/domain_2/12", "intel_ctl/domain_2/13",
            "intel_ctl/domain_2/14", "intel_ctl/domain_2/15",
            "intel_ctl/domain_2/16"
        };
        for (const char *id : kDom2Ids) {
            out.push_back({id, "z790", "intel-ctl-selector-other", kElf, false});
        }
        return out;
    }();
    return catalog;
}

PanelActionTable r8IntelGapsActions() {
    static const PanelAction kActions[] = {
        {"w790", "r8-mb-first-apply",            true,  decodeR8W790FirstApplyCapture},
        {"w890", "r8-mb-ec-edits",               true,  decodeR8W890EcEditsCapture},
        {"w890", "r8-mb-hidden-clock",           false, decodeR8W890HiddenClockCapture},
        {"w890", "r8-mb-dis-ocp",                false, decodeR8W890DisOcpCapture},
        {"z790", "r8-timings-adl-report",        false, decodeR8Z790TimingsAdlCapture},
        {"z790", "r8-adl-timings-windows-report",false, decodeR8Z790AdlTimingsBoundaryCapture},
        {"z790", "r8-intel-ctl-domain2",         true,  decodeR8Z790IntelCtlDomain2Capture}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

// ===========================================================================
// 1. W790 Implementation (w790_mb/pushButton)
// ===========================================================================

W790EcEncodeResult encodeW790BoardEcRail(unsigned railIndex,
                                         const std::string &text,
                                         R8IntelExecutionMode mode) {
    W790EcEncodeResult out;
    if (railIndex >= kW790EcSpecs.size()) {
        out.error = -EINVAL;
        return out;
    }
    const auto &spec = kW790EcSpecs[railIndex];
    out.smbusAddr = 0x22u;
    out.command = spec.command;
    out.baseMv = spec.baseMv;

    std::uint32_t u = 0;
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        if (!parseStrictUInt32(text, u)) {
            out.error = -EINVAL;
            return out;
        }
        out.parsedMv = u;
        if (u >= spec.flipThresholdMv) {
            out.polarityFlipHazard = true;
            out.error = -EINVAL;
            return out;
        }
    } else {
        u = static_cast<std::uint32_t>(boardQtEditNumber(text, false));
        out.parsedMv = u;
    }

    const std::int32_t signedU = static_cast<std::int32_t>(u);
    if (signedU > spec.baseMv - 1) {
        const std::uint32_t steps = (u - static_cast<std::uint32_t>(spec.baseMv)) / 10u;
        out.polarityFlipHazard = (steps >= 128u);
        out.wireByte = static_cast<std::uint8_t>(steps & 0xffu);
    } else {
        const std::uint32_t steps = (static_cast<std::uint32_t>(spec.baseMv) - u) / 10u;
        out.polarityFlipHazard = (steps >= 128u);
        out.wireByte = static_cast<std::uint8_t>((steps | 0x80u) & 0xffu);
    }
    out.decodedBackMv = boardEcDisplayValue(spec.baseMv, out.wireByte);
    return out;
}

W790RefreshResult executeW790Refresh(R8EcTransport &ec,
                                     R8SmbusI2cTransport &smbus,
                                     R8IntelExecutionMode mode) {
    W790RefreshResult res;
    std::array<int, 16> raw{};

    struct ReadSpec {
        const char *labelControl;
        const char *name;
        int kind; // 0=vrmBlock, 1=vrm1310, 2=vrmWord, 3=ecByte
        std::uint8_t addr;
        std::uint8_t pageOrCmd;
        std::uint8_t reg;
        int baseMv;
        int stepMv;
    };
    // Exact 16-read Phase 1 order matching w790_mb::refresh (0xa4d5a0):
    // 3 EC rails FIRST (0x22:{1,2,3}), THEN 5 VRM voltages, 4 LLs, 4 OCPs.
    // Phase 3 publishes 16 QLabels with interleaved LL/OCP mapping:
    //   label_8..12 (5V), label_24/25 (VCore/FIVRA LL), label_26/27 (VCore/FIVRA OCP),
    //   label_44/45 (FAON/EHV LL), label_46/47 (FAON/EHV OCP), label_13/14/16 (3 EC).
    static const std::array<ReadSpec, 16> kReads{{
        {"label_13", "PCH_V082",      3, 0x22u, 0x01u, 0x00u, 820,  0},
        {"label_14", "PCH_V105",      3, 0x22u, 0x02u, 0x00u, 1050, 0},
        {"label_16", "VNN Main",      3, 0x22u, 0x03u, 0x00u, 1020, 0},
        {"label_8",  "VCore_1.8V_In", 0, 0xbeu, 0x00u, 0xcdu, 500, 10},
        {"label_9",  "FIVRA_1.8V_In", 0, 0xbeu, 0x01u, 0xcdu, 500, 10},
        {"label_10", "FAON_1.0v_In",  0, 0xbcu, 0x00u, 0xcdu, 250,  5},
        {"label_11", "EHV_1.8v_In",   0, 0xbcu, 0x01u, 0xcdu, 500, 10},
        {"label_12", "MC_VCCD",       1, 0xc4u, 0x20u, 0x4cu, 1100, 0},
        {"label_24", "VCore LL",      2, 0xbeu, 0x00u, 0x28u, 0,    0},
        {"label_25", "FIVRA LL",      2, 0xbeu, 0x01u, 0x28u, 0,    0},
        {"label_44", "FAON LL",       2, 0xbcu, 0x00u, 0x28u, 0,    0},
        {"label_45", "EHV LL",        2, 0xbcu, 0x01u, 0x28u, 0,    0},
        {"label_26", "VCore OCP",     2, 0xbeu, 0x00u, 0x46u, 0,    0},
        {"label_27", "FIVRA OCP",     2, 0xbeu, 0x01u, 0x46u, 0,    0},
        {"label_46", "FAON OCP",      2, 0xbcu, 0x00u, 0x46u, 0,    0},
        {"label_47", "EHV OCP",       2, 0xbcu, 0x01u, 0x46u, 0,    0}
    }};

    // Phase 1: All 16 hardware reads into stack locals before any UI update.
    for (std::size_t i = 0; i < kReads.size(); ++i) {
        const auto &rd = kReads[i];
        int rc = 0;
        if (rd.kind == 0) {
            rc = w790ReadVrmBlockVoltage(ec, smbus, rd.addr, rd.pageOrCmd, rd.baseMv, rd.stepMv,
                                         mode, raw[i], res.resumeError, res.ecGateLeaked);
        } else if (rd.kind == 1) {
            if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
                R8BusStatus probeDiag;
                const R8BusProbeStatus pst = smbus.probeAddress(rd.addr, &probeDiag);
                if (pst == R8BusProbeStatus::Miss) {
                    res.mcVccdPresent = false;
                    raw[i] = 0;
                    rc = 0;
                } else if (pst == R8BusProbeStatus::BusError) {
                    rc = (probeDiag.error != 0) ? probeDiag.error : -EIO;
                } else {
                    rc = w790ReadVrm1310Voltage(ec, smbus, mode, raw[i], res.resumeError, res.ecGateLeaked);
                }
            } else {
                rc = w790ReadVrm1310Voltage(ec, smbus, mode, raw[i], res.resumeError, res.ecGateLeaked);
            }
        } else if (rd.kind == 2) {
            rc = w790ReadVrmWordReg(ec, smbus, rd.addr, rd.pageOrCmd, rd.reg, mode,
                                    raw[i], res.resumeError, res.ecGateLeaked);
        } else {
            std::uint8_t b = 0;
            rc = smbus.readByte(rd.addr, rd.pageOrCmd, b);
            if (rc == 0) raw[i] = boardEcDisplayValue(rd.baseMv, b);
        }
        if (rc != 0) {
            res.error = rc;
            res.abortedAtReadIndex = static_cast<int>(i);
            return res; // 0 labels updated, clocks not updated
        }
        ++res.hardwareReadsCompleted;
    }

    // Phase 2: Two clockgen reads (fd1 -> d1_5, fd0 -> d1_6).
    double fd1 = 0.0, fd0 = 0.0;
    int rc = decodeClockgenFd(ec, 0xf0u, fd1);
    if (rc != 0 && mode == R8IntelExecutionMode::SafeHardwareWrite) {
        res.error = rc;
        return res;
    }
    rc = decodeClockgenFd(ec, 0xe0u, fd0);
    if (rc != 0 && mode == R8IntelExecutionMode::SafeHardwareWrite) {
        res.error = rc;
        return res;
    }
    res.d1_5Display = boardQtNumber(fd1);
    res.d1_6Display = boardQtNumber(fd0);
    res.clocksUpdated = true;

    // Phase 3: Publish all 16 labels in exact original ELF order:
    // 5 voltages (3..7), VCore/FIVRA LL (8,9), VCore/FIVRA OCP (12,13),
    // FAON/EHV LL (10,11), FAON/EHV OCP (14,15), 3 EC rails (0,1,2).
    static const std::array<std::size_t, 16> kPublishOrder{{
        3u, 4u, 5u, 6u, 7u,
        8u, 9u, 12u, 13u,
        10u, 11u, 14u, 15u,
        0u, 1u, 2u
    }};
    res.labels.reserve(16u);
    for (std::size_t idx : kPublishOrder) {
        W790LabelReading lr;
        lr.control = kReads[idx].labelControl;
        lr.name = kReads[idx].name;
        if (idx == 7u && !res.mcVccdPresent) {
            lr.available = false;
            lr.value = 0;
            lr.display = "N/A";
        } else {
            lr.available = true;
            lr.value = raw[idx];
            lr.display = std::to_string(raw[idx]);
        }
        res.labels.push_back(lr);
    }
    res.labelsUpdated = res.labels.size();
    return res;
}

W790FirstApplyResult executeW790FirstApply(R8EcTransport &ec,
                                           R8SmbusI2cTransport &smbus,
                                           W790FirstApplyState &state,
                                           const W790FirstApplyEdits &edits,
                                           R8IntelExecutionMode mode) {
    W790FirstApplyResult res;
    static const char *const kControls[8] = {
        "lineEdit", "lineEdit_2", "lineEdit_3", "lineEdit_4",
        "lineEdit_5", "lineEdit_6", "lineEdit_7", "lineEdit_8"
    };
    const std::array<std::string, 8> incoming{{
        edits.lineEdit, edits.lineEdit_2, edits.lineEdit_3, edits.lineEdit_4,
        edits.lineEdit_5, edits.lineEdit_6, edits.lineEdit_7, edits.lineEdit_8
    }};

    // Track edit-box residue (non-empty strings never cleared between clicks).
    std::array<std::string, 8> effective;
    for (std::size_t i = 0; i < 8u; ++i) {
        if (!incoming[i].empty()) {
            effective[i] = incoming[i];
            if (state.clickCount > 0 && incoming[i] == state.retainedText[i]) {
                res.residueReappliedControls.push_back(kControls[i]);
            }
            state.retainedText[i] = incoming[i];
        } else if (!state.retainedText[i].empty()) {
            effective[i] = state.retainedText[i];
            res.residueReappliedControls.push_back(kControls[i]);
        }
    }
    ++state.clickCount;

    // Safe-Mode pre-validation of ALL non-empty edits BEFORE any hardware write.
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        struct SafeRange { std::uint32_t minMv; std::uint32_t maxMv; };
        static const std::array<SafeRange, 5> kVrmRanges{{
            {491u, 3049u}, // vrm152c p0 (code 0..255)
            {491u, 3049u}, // vrm152c p1
            {246u, 1524u}, // vrm1528 p0 (5 mV step, code 0..255)
            {491u, 3049u}, // vrm1528 p1
            {1100u, 1800u} // vrm1310 MC_VCCD safe non-wrapping range
        }};
        for (std::size_t i = 0; i < 5u; ++i) {
            if (effective[i].empty()) continue;
            std::uint32_t u = 0;
            if (!parseStrictUInt32(effective[i], u) ||
                u < kVrmRanges[i].minMv || u > kVrmRanges[i].maxMv) {
                res.error = -EINVAL;
                return res;
            }
        }
        for (unsigned i = 0; i < 3u; ++i) {
            if (effective[5u + i].empty()) continue;
            const auto enc = encodeW790BoardEcRail(i, effective[5u + i], mode);
            if (enc.error != 0) {
                if (enc.polarityFlipHazard) {
                    res.polarityFlipWarnings.push_back(kW790EcSpecs[i].control);
                }
                res.error = enc.error;
                return res;
            }
        }
    }

    // Steps 1..4: vrm152c (0xbe p0/p1) and vrm1528 (0xbc p0/p1).
    struct VrmStep { std::uint8_t addr; std::uint8_t page; int baseMv; int stepMv; };
    static const std::array<VrmStep, 4> kVrmSteps{{
        {0xbeu, 0x00u, 500, 10},
        {0xbeu, 0x01u, 500, 10},
        {0xbcu, 0x00u, 250,  5},
        {0xbcu, 0x01u, 500, 10}
    }};
    for (std::size_t i = 0; i < 4u; ++i) {
        if (effective[i].empty()) continue;
        const auto u = static_cast<std::uint32_t>(boardQtEditNumber(effective[i], false));
        const int rc = w790WriteVrmBlockRail(ec, smbus, kVrmSteps[i].addr, kVrmSteps[i].page,
                                             kVrmSteps[i].baseMv, kVrmSteps[i].stepMv, u, mode,
                                             res.resumeError, res.ecGateLeaked, res.wireLog);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        res.committedControls.push_back(kControls[i]);
    }

    // Step 5: MC_VCCD (vrm1310 @ 0xc4) open-loop +/-10 mV ramp.
    if (!effective[4].empty()) {
        const auto u = static_cast<std::uint32_t>(boardQtEditNumber(effective[4], false));
        const std::int32_t target = static_cast<std::int32_t>(u);
        int curMv = 0;
        int rc = w790ReadVrm1310Voltage(ec, smbus, mode, curMv, res.resumeError, res.ecGateLeaked);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        std::int32_t step = static_cast<std::int32_t>(curMv);
        if (step < target) {
            while (step < target) {
                step += 10;
                if (mode == R8IntelExecutionMode::SafeHardwareWrite && step > target) {
                    step = target;
                }
                rc = w790WriteVrm1310Step(ec, smbus, step, mode, res.resumeError, res.ecGateLeaked);
                if (rc != 0) {
                    res.error = rc;
                    return res;
                }
                res.mcVccdRampSteps.push_back(step);
                res.wireLog.push_back("vrm1310_step mv=" + std::to_string(step));
            }
        } else if (step > target) {
            while (step > target) {
                step -= 10;
                if (mode == R8IntelExecutionMode::SafeHardwareWrite && step < target) {
                    step = target;
                }
                rc = w790WriteVrm1310Step(ec, smbus, step, mode, res.resumeError, res.ecGateLeaked);
                if (rc != 0) {
                    res.error = rc;
                    return res;
                }
                res.mcVccdRampSteps.push_back(step);
                res.wireLog.push_back("vrm1310_step mv=" + std::to_string(step));
            }
        }
        res.committedControls.push_back(kControls[4]);
    }

    // Steps 6..8: EC SMBus 0x22:{1,2,3} rails.
    for (unsigned i = 0; i < 3u; ++i) {
        if (effective[5u + i].empty()) continue;
        const auto enc = encodeW790BoardEcRail(i, effective[5u + i], mode);
        if (enc.polarityFlipHazard) {
            res.polarityFlipWarnings.push_back(kW790EcSpecs[i].control);
        }
        const int rc = smbus.writeByte(enc.smbusAddr, enc.command, enc.wireByte);
        if (rc != 0 && mode == R8IntelExecutionMode::SafeHardwareWrite) {
            res.error = rc;
            return res;
        }
        res.wireLog.push_back("ec_wr 0x22:0x" + hexByte(enc.command) + "=0x" + hexByte(enc.wireByte));
        res.committedControls.push_back(kW790EcSpecs[i].control);
    }

    // Step 9: Modal dialog ("Write", "Applied!") -- unconditional in ELF.
    res.dialogShown = true;
    res.dialogTitle = "Write";
    res.dialogBody = "Applied!";

    // Step 10: Independent refresh().
    res.refreshResult = executeW790Refresh(ec, smbus, mode);
    if (res.refreshResult.error != 0) res.error = res.refreshResult.error;
    if (res.refreshResult.resumeError != 0 && res.resumeError == 0) {
        res.resumeError = res.refreshResult.resumeError;
    }
    if (res.refreshResult.ecGateLeaked) res.ecGateLeaked = true;
    return res;
}

// ===========================================================================
// 2. W890 Implementation (11 partials)
// ===========================================================================

const std::array<W890EcRailSpec, 5> &w890EcRailSpecs() {
    static const std::array<W890EcRailSpec, 5> kSpecs{{
        {"w890_mb/lineEdit_6",  "lineEdit_6",  "label_13", "PCH_V082",  820, 1800u,    0u, 0x22u, 0x02u},
        {"w890_mb/lineEdit_7",  "lineEdit_7",  "label_14", "PCH_V105", 1050, 1800u,    0u, 0x22u, 0x01u},
        {"w890_mb/lineEdit_8",  "lineEdit_8",  "label_16", "VNN Main", 1020, 1800u,    0u, 0x20u, 0x03u},
        {"w890_mb/lineEdit_10", "lineEdit_10", "label_20", "CPU 3.3V", 3300, 4200u, 2030u, 0x20u, 0x02u},
        {"w890_mb/lineEdit_11", "lineEdit_11", "label_22", "PCH_V18A", 1800, 2800u,  530u, 0x20u, 0x01u}
    }};
    return kSpecs;
}

W890EcEncodeResult encodeW890BoardEcRail(unsigned railIndex,
                                         const std::string &text,
                                         R8IntelExecutionMode mode) {
    W890EcEncodeResult out;
    const auto &specs = w890EcRailSpecs();
    if (railIndex >= specs.size()) {
        out.error = -EINVAL;
        return out;
    }
    const auto &spec = specs[railIndex];
    out.smbusAddr = spec.smbusAddr;
    out.command = spec.command;
    out.baseMv = spec.baseMv;

    std::uint32_t u = 0;
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        if (!parseStrictUInt32(text, u)) {
            out.error = -EINVAL;
            return out;
        }
        out.parsedMv = u;
        if (u < spec.safeMinMv) {
            out.wrapHazard = true;
            out.error = -EINVAL;
            return out;
        }
    } else {
        u = static_cast<std::uint32_t>(boardQtEditNumber(text, false));
        out.parsedMv = u;
    }

    if (u > spec.maxClampMv) {
        u = spec.maxClampMv;
        out.clampedUpper = true;
    }
    out.clampedMv = u;

    const auto baseU = static_cast<std::uint32_t>(spec.baseMv);
    if (u <= baseU - 1u) {
        const std::uint32_t steps = (baseU - u) / 10u;
        out.wrapHazard = (steps > 127u);
        out.wireByte = static_cast<std::uint8_t>((steps | 0x80u) & 0xffu);
    } else {
        const std::uint32_t steps = (u - baseU) / 10u;
        out.wrapHazard = (steps > 127u);
        out.wireByte = static_cast<std::uint8_t>(steps & 0xffu);
    }
    out.decodedBackMv = boardEcDisplayValue(spec.baseMv, out.wireByte);
    return out;
}

W890HiddenClockState queryW890HiddenClockControls() {
    W890HiddenClockState st;
    st.controls = {{
        {"w890_mb/d1_5",         "d1_5",         "QLineEdit",   false, false, "unconnected; hidden in w890_mb::C2"},
        {"w890_mb/d1_6",         "d1_6",         "QLineEdit",   false, false, "unconnected; hidden in w890_mb::C2"},
        {"w890_mb/pushButton_7", "pushButton_7", "QPushButton", false, false, "5-byte endbr64; ret no-op (0xa5ff10)"}
    }};
    st.clockReadsIssued = 0;
    st.busOpsIssued = 0;
    return st;
}

int executeW890HiddenClockButtonNoOp(R8LowLevelBus *bus,
                                     R8EcTransport *ec,
                                     R8SmbusI2cTransport *smbus,
                                     std::size_t *busOpsOut) {
    (void)bus;
    (void)ec;
    (void)smbus;
    if (busOpsOut) *busOpsOut = 0u;
    return 0;
}

W890RefreshResult executeW890Refresh(R8EcTransport &ec,
                                     R8SmbusI2cTransport &smbus,
                                     bool probeB4Present,
                                     R8IntelExecutionMode mode) {
    W890RefreshResult res;
    res.clockReadsIssued = 0u; // w890_mb::refresh makes zero clockgen calls
    const std::uint8_t addr38 = probeB4Present ? 0xb0u : 0xa4u;
    const std::uint8_t addr40 = probeB4Present ? 0xb4u : 0xa8u;

    struct W890Read {
        const char *labelControl;
        const char *name;
        bool isEc;
        std::uint8_t addr;
        std::uint8_t pageOrCmd;
        std::uint8_t reg;
        int ecBase;
    };
    // Exact w890_mb::refresh (0xa5f290) hardware read order:
    // 5 EC rails FIRST (0x22:1 PCH_V105, 0x22:2 PCH_V082, 0x20:3 VNN Main, 0x20:2 CPU 3.3V, 0x20:1 PCH_V18A),
    // THEN 6 VRM voltages, 4 LLs, 4 OCPs.
    const std::array<W890Read, 19> reads{{
        // 5 EC rails FIRST (0x22:1 before 0x22:2!)
        {"label_14", "PCH_V105",      true,  0x22u,  0x01u, 0x00u, 1050},
        {"label_13", "PCH_V082",      true,  0x22u,  0x02u, 0x00u,  820},
        {"label_16", "VNN Main",      true,  0x20u,  0x03u, 0x00u, 1020},
        {"label_20", "CPU 3.3V",      true,  0x20u,  0x02u, 0x00u, 3300},
        {"label_22", "PCH_V18A",      true,  0x20u,  0x01u, 0x00u, 1800},
        // 6 VRM voltages
        {"label_8",  "VCore_1.8V_In", false, 0xa0u,  0x00u, 0x8bu, 0},
        {"label_9",  "FIVRA_1.8V_In", false, addr38, 0x01u, 0x8bu, 0},
        {"label_10", "FAON_1.0v_In",  false, addr38, 0x00u, 0x8bu, 0},
        {"label_11", "EHV_1.8v_In",   false, addr40, 0x00u, 0x8bu, 0},
        {"label_12", "MC_VCCD0",      false, 0xacu,  0x00u, 0x8bu, 0},
        {"label_18", "MC_VCCD1",      false, 0xacu,  0x01u, 0x8bu, 0},
        // 4 load-lines
        {"label_24", "VCore LL",      false, 0xa0u,  0x00u, 0x28u, 0},
        {"label_25", "FIVRA LL",      false, addr38, 0x01u, 0x28u, 0},
        {"label_44", "FAON LL",       false, addr38, 0x00u, 0x28u, 0},
        {"label_45", "EHV LL",        false, addr40, 0x00u, 0x28u, 0},
        // 4 OCPs
        {"label_26", "VCore OCP",     false, 0xa0u,  0x00u, 0x46u, 0},
        {"label_27", "FIVRA OCP",     false, addr38, 0x01u, 0x46u, 0},
        {"label_46", "FAON OCP",      false, addr38, 0x00u, 0x46u, 0},
        {"label_47", "EHV OCP",       false, addr40, 0x00u, 0x46u, 0}
    }};

    std::array<int, 19> vals{};
    for (std::size_t i = 0; i < reads.size(); ++i) {
        int rc = 0;
        if (!reads[i].isEc) {
            rc = w890ReadVrmReg(ec, smbus, reads[i].addr, reads[i].pageOrCmd, reads[i].reg,
                                mode, vals[i], res.resumeError, res.ecGateLeaked);
        } else {
            std::uint8_t b = 0;
            rc = smbus.readByte(reads[i].addr, reads[i].pageOrCmd, b);
            if (rc == 0) vals[i] = boardEcDisplayValue(reads[i].ecBase, b);
        }
        if (rc != 0) {
            res.error = rc;
            res.abortedAtReadIndex = static_cast<int>(i);
            return res;
        }
    }

    // Exact publication order: 6 voltages (5..10), VCore/FIVRA LL (11,12),
    // VCore/FIVRA OCP (15,16), FAON/EHV LL (13,14), FAON/EHV OCP (17,18),
    // then PCH_V082 (1), PCH_V105 (0), VNN Main (2), CPU 3.3V (3), PCH_V18A (4).
    static const std::array<std::size_t, 19> kPublishOrder{{
        5u, 6u, 7u, 8u, 9u, 10u,
        11u, 12u, 15u, 16u,
        13u, 14u, 17u, 18u,
        1u, 0u, 2u, 3u, 4u
    }};
    res.labels.reserve(19u);
    for (std::size_t idx : kPublishOrder) {
        W890LabelReading lr;
        lr.control = reads[idx].labelControl;
        lr.name = reads[idx].name;
        lr.value = vals[idx];
        lr.display = std::to_string(vals[idx]);
        res.labels.push_back(lr);
    }
    res.labelsUpdated = res.labels.size();
    return res;
}

W890PrimaryApplyResult executeW890PrimaryApply(R8EcTransport &ec,
                                               R8SmbusI2cTransport &smbus,
                                               W890PrimaryApplyState &state,
                                               const W890PrimaryApplyEdits &edits,
                                               bool probeB4Present,
                                               R8IntelExecutionMode mode) {
    W890PrimaryApplyResult res;
    static const char *const kControls[11] = {
        "lineEdit", "lineEdit_2", "lineEdit_3", "lineEdit_4", "lineEdit_5", "lineEdit_9",
        "lineEdit_6", "lineEdit_7", "lineEdit_8", "lineEdit_10", "lineEdit_11"
    };
    const std::array<std::string, 11> incoming{{
        edits.lineEdit, edits.lineEdit_2, edits.lineEdit_3, edits.lineEdit_4,
        edits.lineEdit_5, edits.lineEdit_9, edits.lineEdit_6, edits.lineEdit_7,
        edits.lineEdit_8, edits.lineEdit_10, edits.lineEdit_11
    }};

    std::array<std::string, 11> effective;
    for (std::size_t i = 0; i < 11u; ++i) {
        if (!incoming[i].empty()) {
            effective[i] = incoming[i];
            if (state.clickCount > 0 && incoming[i] == state.retainedText[i]) {
                res.residueReappliedControls.push_back(kControls[i]);
            }
            state.retainedText[i] = incoming[i];
        } else if (!state.retainedText[i].empty()) {
            effective[i] = state.retainedText[i];
            res.residueReappliedControls.push_back(kControls[i]);
        }
    }
    ++state.clickCount;

    // Safe-Mode pre-validation BEFORE issuing any SMBus write.
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        for (std::size_t i = 0; i < 6u; ++i) {
            if (effective[i].empty()) continue;
            std::uint32_t u = 0;
            if (!parseStrictUInt32(effective[i], u)) {
                res.error = -EINVAL;
                return res;
            }
        }
        for (unsigned i = 0; i < 5u; ++i) {
            if (effective[6u + i].empty()) continue;
            const auto enc = encodeW890BoardEcRail(i, effective[6u + i], mode);
            if (enc.error != 0) {
                if (enc.wrapHazard) res.wrapHazardControls.push_back(w890EcRailSpecs()[i].control);
                res.error = enc.error;
                return res;
            }
        }
    }

    const std::uint8_t addr38 = probeB4Present ? 0xb0u : 0xa4u;
    const std::uint8_t addr40 = probeB4Present ? 0xb4u : 0xa8u;
    struct VrmPrimary { std::uint8_t addr; std::uint8_t page; std::uint32_t maxMv; };
    const std::array<VrmPrimary, 6> kVrms{{
        {0xa0u,  0x00u, 2800u}, // lineEdit   VCore_1.8V_In
        {addr38, 0x01u, 2800u}, // lineEdit_2 FIVRA_1.8V_In
        {addr38, 0x00u, 1800u}, // lineEdit_3 FAON_1.0v_In
        {addr40, 0x00u, 2800u}, // lineEdit_4 EHV_1.8v_In
        {0xacu,  0x00u, 1800u}, // lineEdit_5 MC_VCCD0
        {0xacu,  0x01u, 1800u}  // lineEdit_9 MC_VCCD1
    }};

    for (std::size_t i = 0; i < 6u; ++i) {
        if (effective[i].empty()) continue;
        std::uint32_t u = static_cast<std::uint32_t>(boardQtEditNumber(effective[i], false));
        if (u > kVrms[i].maxMv) u = kVrms[i].maxMv;
        const int rc = w890WriteVrmReg(ec, smbus, kVrms[i].addr, kVrms[i].page, 0x21u,
                                       static_cast<std::uint16_t>(u), mode,
                                       res.resumeError, res.ecGateLeaked);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        res.wireLog.push_back("vrm_wr 0x" + hexByte(kVrms[i].addr) + " p=" +
                              std::to_string(kVrms[i].page) + " mv=" + std::to_string(u));
        res.committedControls.push_back(kControls[i]);
    }

    for (unsigned i = 0; i < 5u; ++i) {
        if (effective[6u + i].empty()) continue;
        const auto enc = encodeW890BoardEcRail(i, effective[6u + i], mode);
        if (enc.wrapHazard) res.wrapHazardControls.push_back(w890EcRailSpecs()[i].control);
        const int rc = smbus.writeByte(enc.smbusAddr, enc.command, enc.wireByte);
        if (rc != 0 && mode == R8IntelExecutionMode::SafeHardwareWrite) {
            res.error = rc;
            return res;
        }
        res.wireLog.push_back("ec_wr 0x" + hexByte(enc.smbusAddr) + ":0x" +
                              hexByte(enc.command) + "=0x" + hexByte(enc.wireByte));
        res.committedControls.push_back(kControls[6u + i]);
    }

    res.dialogShown = true;
    res.dialogTitle = "Write";
    res.dialogBody = "Applied!";
    res.refreshResult = executeW890Refresh(ec, smbus, probeB4Present, mode);
    if (res.refreshResult.error != 0) res.error = res.refreshResult.error;
    if (res.refreshResult.resumeError != 0 && res.resumeError == 0) {
        res.resumeError = res.refreshResult.resumeError;
    }
    if (res.refreshResult.ecGateLeaked) res.ecGateLeaked = true;
    return res;
}

W890SecondaryApplyResult executeW890SecondaryApply(R8EcTransport &ec,
                                                   R8SmbusI2cTransport &smbus,
                                                   const W890SecondaryApplyEdits &edits,
                                                   bool probeB4Present,
                                                   R8IntelExecutionMode mode) {
    W890SecondaryApplyResult res;
    const std::uint8_t addr38 = probeB4Present ? 0xb0u : 0xa4u;
    const std::uint8_t addr40 = probeB4Present ? 0xb4u : 0xa8u;

    // Exact interleaved LL/OCP order: 12, 13, 14, 15, 20, 21, 22, 23 (0xa60be0).
    struct SecField {
        const char *control;
        const std::string *text;
        std::uint8_t addr;
        std::uint8_t page;
        std::uint8_t reg;
        const char *tag;
    };
    const std::array<SecField, 8> fields{{
        {"lineEdit_12", &edits.lineEdit_12, 0xa0u,  0x00u, 0x28u, "wr_ll"},
        {"lineEdit_13", &edits.lineEdit_13, addr38, 0x01u, 0x28u, "wr_ll2"},
        {"lineEdit_14", &edits.lineEdit_14, 0xa0u,  0x00u, 0x46u, "wr_ocp1"},
        {"lineEdit_15", &edits.lineEdit_15, addr38, 0x01u, 0x46u, "wr_ocp2"},
        {"lineEdit_20", &edits.lineEdit_20, addr38, 0x00u, 0x28u, "wr_ll"},
        {"lineEdit_21", &edits.lineEdit_21, addr40, 0x00u, 0x28u, "wr_ll"},
        {"lineEdit_22", &edits.lineEdit_22, addr38, 0x00u, 0x46u, "wr_ocp1"},
        {"lineEdit_23", &edits.lineEdit_23, addr40, 0x00u, 0x46u, "wr_ocp1"}
    }};

    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        for (const auto &f : fields) {
            if (f.text->empty()) continue;
            std::uint32_t u = 0;
            if (!parseStrictUInt32(*f.text, u) || u > 65535u) {
                res.error = -EINVAL;
                return res;
            }
        }
    }

    for (const auto &f : fields) {
        if (f.text->empty()) continue;
        const auto u = static_cast<std::uint32_t>(boardQtEditNumber(*f.text, false));
        const int rc = w890WriteVrmReg(ec, smbus, f.addr, f.page, f.reg,
                                       static_cast<std::uint16_t>(u & 0xffffu), mode,
                                       res.resumeError, res.ecGateLeaked);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        res.committedControls.push_back(f.control);
        res.wireLog.push_back(std::string(f.control) + ":" + f.tag + "@0x" +
                              hexByte(f.addr) + "/p" + std::to_string(f.page) +
                              "=" + std::to_string(u));
    }

    res.dialogShown = true;
    res.dialogTitle = "Write";
    res.dialogBody = "Applied!";
    res.refreshResult = executeW890Refresh(ec, smbus, probeB4Present, mode);
    if (res.refreshResult.error != 0) res.error = res.refreshResult.error;
    if (res.refreshResult.resumeError != 0 && res.resumeError == 0) {
        res.resumeError = res.refreshResult.resumeError;
    }
    if (res.refreshResult.ecGateLeaked) res.ecGateLeaked = true;
    return res;
}

W890DisOcpResult executeW890DisOcp(R8EcTransport &ec,
                                   R8SmbusI2cTransport &smbus,
                                   R8IntelExecutionMode mode,
                                   bool safeCoverPage1Reg46) {
    W890DisOcpResult res;
    res.dialogShown = false;
    res.refreshCalled = false;
    res.touchedNonVcoreControllers = false;

    const auto runPhase = [&](const char *phaseName, std::uint8_t page, bool writeReg46) -> int {
        const auto pushStep = [&](const char *op, std::uint8_t addr, std::uint8_t cmd,
                                  std::uint16_t val, const std::vector<std::uint8_t> &blk) {
            W890DisOcpWireStep s;
            s.phase = phaseName;
            s.op = op;
            s.address = addr;
            s.command = cmd;
            s.value = val;
            s.block = blk;
            res.steps.push_back(s);
        };

        const std::vector<std::uint8_t> blk1 = {0xffu, 0x27u, 0x00u, 0x00u};
        const std::vector<std::uint8_t> blk2 = {0xd4u, 0x28u, 0x00u, 0x00u};
        const std::uint8_t cmdFd = 0xfdu;

        if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
            R8EcArbitrationGuard guard(&ec, &res.resumeError);
            if (guard.acquireError() != 0) return guard.acquireError();
            pushStep("stopec", 0x00u, 0x04u, 0x00u, {});

            int rc = smbus.writeByte(0xa0u, 0x00u, page);
            if (rc != 0) return rc;
            pushStep("write-byte", 0xa0u, 0x00u, page, {});

            rc = smbus.writeBlock(0xa0u, &cmdFd, 1u, blk1.data(), blk1.size());
            if (rc != 0) return rc;
            pushStep("write-block", 0xa0u, 0xfdu, 0u, blk1);

            rc = smbus.writeByte(0xa0u, 0xfeu, 0x20u);
            if (rc != 0) return rc;
            pushStep("write-byte", 0xa0u, 0xfeu, 0x20u, {});

            rc = smbus.writeByte(0xa0u, 0xfeu, 0x1du);
            if (rc != 0) return rc;
            pushStep("write-byte", 0xa0u, 0xfeu, 0x1du, {});

            rc = smbus.writeBlock(0xa0u, &cmdFd, 1u, blk2.data(), blk2.size());
            if (rc != 0) return rc;
            pushStep("write-block", 0xa0u, 0xfdu, 0u, blk2);

            rc = smbus.writeByte(0xa0u, 0xfeu, 0x20u);
            if (rc != 0) return rc;
            pushStep("write-byte", 0xa0u, 0xfeu, 0x20u, {});

            rc = smbus.writeByte(0xa0u, 0xfeu, 0x1du);
            if (rc != 0) return rc;
            pushStep("write-byte", 0xa0u, 0xfeu, 0x1du, {});

            rc = smbus.writeWord(0xa0u, 0x5bu, 0xebffu);
            if (rc != 0) return rc;
            pushStep("write-word", 0xa0u, 0x5bu, 0xebffu, {});

            if (writeReg46) {
                rc = smbus.writeByte(0xa0u, 0x46u, 0xffu);
                if (rc != 0) return rc;
                pushStep("write-byte", 0xa0u, 0x46u, 0xffu, {});
                if (page == 0u) res.page0Reg46Written = true;
                else res.page1Reg46Written = true;
            }

            const int rel = guard.release();
            pushStep("startec", 0x00u, 0x04u, 0x02u, {});
            return rel;
        }

        // FaithfulElfReplay: exact 21-step wire sequence (Page 0 has 0x46, Page 1 omits 0x46).
        (void)ec.stopEc();
        pushStep("stopec", 0x00u, 0x04u, 0x00u, {});
        (void)smbus.writeByte(0xa0u, 0x00u, page);
        pushStep("write-byte", 0xa0u, 0x00u, page, {});
        (void)smbus.writeBlock(0xa0u, &cmdFd, 1u, blk1.data(), blk1.size());
        pushStep("write-block", 0xa0u, 0xfdu, 0u, blk1);
        (void)smbus.writeByte(0xa0u, 0xfeu, 0x20u);
        pushStep("write-byte", 0xa0u, 0xfeu, 0x20u, {});
        (void)smbus.writeByte(0xa0u, 0xfeu, 0x1du);
        pushStep("write-byte", 0xa0u, 0xfeu, 0x1du, {});
        (void)smbus.writeBlock(0xa0u, &cmdFd, 1u, blk2.data(), blk2.size());
        pushStep("write-block", 0xa0u, 0xfdu, 0u, blk2);
        (void)smbus.writeByte(0xa0u, 0xfeu, 0x20u);
        pushStep("write-byte", 0xa0u, 0xfeu, 0x20u, {});
        (void)smbus.writeByte(0xa0u, 0xfeu, 0x1du);
        pushStep("write-byte", 0xa0u, 0xfeu, 0x1du, {});
        (void)smbus.writeWord(0xa0u, 0x5bu, 0xebffu);
        pushStep("write-word", 0xa0u, 0x5bu, 0xebffu, {});
        if (writeReg46) {
            (void)smbus.writeByte(0xa0u, 0x46u, 0xffu);
            pushStep("write-byte", 0xa0u, 0x46u, 0xffu, {});
            if (page == 0u) res.page0Reg46Written = true;
            else res.page1Reg46Written = true;
        }
        (void)ec.startEc();
        pushStep("startec", 0x00u, 0x04u, 0x02u, {});
        return 0;
    };

    int rc = runPhase("disoc", 0x00u, true);
    if (rc != 0) {
        res.error = rc;
        return res;
    }
    const bool doPage1Reg46 = (mode == R8IntelExecutionMode::SafeHardwareWrite) && safeCoverPage1Reg46;
    rc = runPhase("disoc2", 0x01u, doPage1Reg46);
    if (rc != 0) res.error = rc;
    return res;
}

// ===========================================================================
// 3. Z790 intel_memtime::timings_adl (78 partials / 109 total rows)
// ===========================================================================

const std::vector<Z790TimingsAdlRowSpec> &z790TimingsAdlRows() {
    static const std::vector<Z790TimingsAdlRowSpec> kRows = {
        // Section 0: Primary (6 rows: 0..5, all partial)
        {  0, true,  0, "TCL",                           0xe070u, false, false, 16, 22, 0},
        {  1, true,  0, "tRCD",                          0xe004u, false, false, 19, 26, 0},
        {  2, true,  0, "tRCD WR",                   0xfedce000u, true,  true,  24, 31, 0},
        {  3, true,  0, "tRP",                           0xe000u, false, false,  0,  7, 0},
        {  4, true,  0, "tRAS",                          0xe004u, false, false, 10, 18, 0},
        {  5, true,  0, "CMD Rate",                      0xe088u, false, false,  3,  4, 1},

        // Section 1: Secondary (8 rows: 6..13; Row 9 tREFi recovered)
        {  6, true,  1, "tRRD_sg",                       0xe008u, false, false,  9, 14, 0},
        {  7, true,  1, "tRRD_dg",                       0xe008u, false, false, 15, 21, 0},
        {  8, true,  1, "tRFC",                          0xe43cu, false, false, 18, 30, 0},
        {  9, false, 1, "tREFi",                         0xe43cu, false, false,  0, 17, 0},
        { 10, true,  1, "tRTP",                          0xe004u, false, false, 19, 26, 0}, // legacy bug = tRCD; safe = 0xe000[19:13]
        { 11, true,  1, "tFAW",                          0xe008u, false, false,  0,  8, 0},
        { 12, true,  1, "tCKE",                          0xe050u, false, false,  0,  6, 0},
        { 13, true,  1, "tWCL",                          0xe070u, false, false, 24, 31, 0},

        // Section 2: Turnaround (22 rows: 14..35, all partial)
        { 14, true,  2, "tRDRD_sg",                      0xe00cu, false, false,  0,  6, 0},
        { 15, true,  2, "tRDRD_dg",                      0xe00cu, false, false,  8, 14, 0},
        { 16, true,  2, "tRDWR_sg",                      0xe010u, false, false,  0,  7, 0},
        { 17, true,  2, "tRDWR_dg",                      0xe010u, false, false,  8, 15, 0},
        { 18, true,  2, "tWRWR_sg",                      0xe018u, false, false,  0,  6, 0},
        { 19, true,  2, "tWRWR_dg",                      0xe018u, false, false,  8, 14, 0},
        { 20, true,  2, "tWRRD_sg",                      0xe014u, false, false,  0,  8, 0},
        { 21, true,  2, "tWRRD_dg",                      0xe014u, false, false,  9, 17, 0},
        { 22, true,  2, "tRDRD_dr",                      0xe00cu, false, false, 16, 23, 0},
        { 23, true,  2, "tRDRD_dd",                      0xe00cu, false, false, 24, 31, 0},
        { 24, true,  2, "tRDWR_dr",                      0xe010u, false, false, 16, 23, 0},
        { 25, true,  2, "tRDWR_dd",                      0xe010u, false, false, 24, 31, 0},
        { 26, true,  2, "tWRWR_dr",                      0xe018u, false, false, 16, 22, 0},
        { 27, true,  2, "tWRWR_dd",                      0xe018u, false, false, 24, 31, 0},
        { 28, true,  2, "tWRRD_dr",                      0xe014u, false, false, 18, 24, 0},
        { 29, true,  2, "tWRRD_dd",                      0xe014u, false, false, 25, 31, 0},
        { 30, true,  2, "tRDPRE",                        0xe000u, false, false, 13, 19, 0},
        { 31, true,  2, "tWRPRE",                        0xe004u, false, false,  0,  9, 0},
        { 32, true,  2, "tPRPDEN",                       0xe054u, false, false, 27, 31, 0},
        { 33, true,  2, "tRDPDEN",                       0xe050u, false, false, 21, 28, 0},
        { 34, true,  2, "tWRPDEN",                       0xe054u, false, false,  0,  9, 0},
        { 35, true,  2, "tCPDED",                        0xe08cu, false, false, 24, 28, 0},

        // Section 3: Ext/Ref (4 rows: 36..39, all recovered)
        { 36, false, 3, "tRPab_ext",                     0xe000u, false, false,  8, 12, 0},
        { 37, false, 3, "tPPD",                          0xe000u, false, false, 20, 23, 0},
        { 38, false, 3, "trefsbrd_A0",                   0xe008u, false, false, 25, 31, 0},
        { 39, false, 3, "trefsbrd",                      0xe008u, false, false, 24, 31, 0},

        // Section 4: Misc/ODT (26 rows: 40..65, all recovered)
        { 40, false, 4, "reset_on_command",              0xe0bcu, false, false,  1,  4, 0},
        { 41, false, 4, "reset_delay",                   0xe0bcu, false, false,  5,  7, 0},
        { 42, false, 4, "tCAL",                          0xe088u, false, false, 19, 21, 0},
        { 43, false, 4, "tXPDLL",                        0xe050u, false, false, 14, 20, 0},
        { 44, false, 4, "tXP",                           0xe050u, false, false,  7, 13, 0},
        { 45, false, 4, "tAONPD",                        0xe074u, false, false,  0,  5, 0},
        { 46, false, 4, "tZQCS",                         0xe448u, false, false, 10, 20, 0},
        { 47, false, 4, "oref_ri",                       0xe438u, false, false,  0,  7, 0},
        { 48, false, 4, "refresh_hp_wm",                 0xe438u, false, false,  8, 11, 0},
        { 49, false, 4, "refresh_panic_wm",              0xe438u, false, false, 12, 15, 0},
        { 50, false, 4, "tREFIx9",                       0xe438u, false, false, 24, 31, 0},
        { 51, false, 4, "tXSDLL",                        0xe440u, false, false,  0, 12, 0},
        { 52, false, 4, "tZQOPER",                       0xe440u, false, false, 13, 23, 0},
        { 53, false, 4, "tMOD",                          0xe440u, false, false, 24, 30, 0},
        { 54, false, 4, "Ref_interval",                  0xe444u, false, false,  0, 12, 0},
        { 55, false, 4, "Ref_stagger_en",                0xe444u, false, false, 15, 15, 0},
        { 56, false, 4, "ref_stagger_mode",              0xe444u, false, false, 16, 16, 0},
        { 57, false, 4, "Disable_stolen_refresh",        0xe444u, false, false, 13, 13, 0},
        { 58, false, 4, "en_ref_type_display",           0xe444u, false, false, 14, 14, 0},
        { 59, false, 4, "ODT_Read_Duration",             0xe070u, false, false,  0,  3, 0},
        { 60, false, 4, "ODT_Read_Delay",                0xe070u, false, false,  4,  7, 0},
        { 61, false, 4, "ODT_Write_Duration",            0xe070u, false, false,  8, 11, 0},
        { 62, false, 4, "ODT_Write_Delay",               0xe070u, false, false, 12, 15, 0},
        { 63, false, 4, "dis_odt",                       0xe028u, false, false, 12, 12, 0},
        { 64, false, 4, "dis_async_odt",                 0xe02cu, false, false,  4,  4, 0},
        { 65, false, 4, "Write_Early_ODT",               0xe074u, false, false,  6,  6, 0},

        // Section 5: Sched/PD (11 rows: 66..76, all partial)
        { 66, true,  5, "Dis_Opp_rd",                    0xe110u, false, false,  0,  0, 0},
        { 67, true,  5, "ACT_Enable",                    0xe110u, false, false,  1,  1, 0},
        { 68, true,  5, "PRE_Enable",                    0xe110u, false, false,  2,  2, 0},
        { 69, true,  5, "MAX_RPQ_CAS",                   0xe110u, false, false,  3,  6, 0},
        { 70, true,  5, "Power Down",                    0xe0b8u, false, false, 30, 30, 0},
        { 71, true,  5, "PDWN_idle_counter",             0xe01cu, false, false,  0, 11, 0},
        { 72, true,  5, "APD",                           0xe040u, false, false, 24, 24, 0},
        { 73, true,  5, "PPD",                           0xe040u, false, false, 25, 25, 0},
        { 74, true,  5, "Global_PD",                     0xe044u, false, false,  8,  8, 0},
        { 75, true,  5, "TT_idle_counter",               0xe044u, false, false,  0,  0, 0}, // 1-bit [0:0]
        { 76, true,  5, "dis_cke_tt",                    0xe044u, false, false,  9,  9, 0},

        // Section 6: RTL (32 rows: 77..108, all partial, fixedOffset = true)
        { 77, true,  6, "Round Trip Latency MC0 CH0 R0", 0xe020u,  true, false,  0,  7, 0},
        { 78, true,  6, "Round Trip Latency MC0 CH0 R1", 0xe020u,  true, false,  8, 15, 0},
        { 79, true,  6, "Round Trip Latency MC0 CH0 R2", 0xe020u,  true, false, 16, 23, 0},
        { 80, true,  6, "Round Trip Latency MC0 CH0 R3", 0xe020u,  true, false, 24, 31, 0},
        { 81, true,  6, "Round Trip Latency MC0 CH0 R4", 0xe024u,  true, false,  0,  7, 0},
        { 82, true,  6, "Round Trip Latency MC0 CH0 R5", 0xe024u,  true, false,  8, 15, 0},
        { 83, true,  6, "Round Trip Latency MC0 CH0 R6", 0xe024u,  true, false, 16, 23, 0},
        { 84, true,  6, "Round Trip Latency MC0 CH0 R7", 0xe024u,  true, false, 24, 31, 0},
        { 85, true,  6, "Round Trip Latency MC0 CH1 R0", 0xe820u,  true, false,  0,  7, 0},
        { 86, true,  6, "Round Trip Latency MC0 CH1 R1", 0xe820u,  true, false,  8, 15, 0},
        { 87, true,  6, "Round Trip Latency MC0 CH1 R2", 0xe820u,  true, false, 16, 23, 0},
        { 88, true,  6, "Round Trip Latency MC0 CH1 R3", 0xe820u,  true, false, 24, 31, 0},
        { 89, true,  6, "Round Trip Latency MC0 CH1 R4", 0xe824u,  true, false,  0,  7, 0},
        { 90, true,  6, "Round Trip Latency MC0 CH1 R5", 0xe824u,  true, false,  8, 15, 0},
        { 91, true,  6, "Round Trip Latency MC0 CH1 R6", 0xe824u,  true, false, 16, 23, 0},
        { 92, true,  6, "Round Trip Latency MC0 CH1 R7", 0xe824u,  true, false, 24, 31, 0},
        { 93, true,  6, "Round Trip Latency MC1 CH0 R0", 0x1e020u, true, false,  0,  7, 0},
        { 94, true,  6, "Round Trip Latency MC1 CH0 R1", 0x1e020u, true, false,  8, 15, 0},
        { 95, true,  6, "Round Trip Latency MC1 CH0 R2", 0x1e020u, true, false, 16, 23, 0},
        { 96, true,  6, "Round Trip Latency MC1 CH0 R3", 0x1e020u, true, false, 24, 31, 0},
        { 97, true,  6, "Round Trip Latency MC1 CH0 R4", 0x1e024u, true, false,  0,  7, 0},
        { 98, true,  6, "Round Trip Latency MC1 CH0 R5", 0x1e024u, true, false,  8, 15, 0},
        { 99, true,  6, "Round Trip Latency MC1 CH0 R6", 0x1e024u, true, false, 16, 23, 0},
        {100, true,  6, "Round Trip Latency MC1 CH0 R7", 0x1e024u, true, false, 24, 31, 0},
        {101, true,  6, "Round Trip Latency MC1 CH1 R0", 0x1e820u, true, false,  0,  7, 0},
        {102, true,  6, "Round Trip Latency MC1 CH1 R1", 0x1e820u, true, false,  8, 15, 0},
        {103, true,  6, "Round Trip Latency MC1 CH1 R2", 0x1e820u, true, false, 16, 23, 0},
        {104, true,  6, "Round Trip Latency MC1 CH1 R3", 0x1e820u, true, false, 24, 31, 0},
        {105, true,  6, "Round Trip Latency MC1 CH1 R4", 0x1e824u, true, false,  0,  7, 0},
        {106, true,  6, "Round Trip Latency MC1 CH1 R5", 0x1e824u, true, false,  8, 15, 0},
        {107, true,  6, "Round Trip Latency MC1 CH1 R6", 0x1e824u, true, false, 16, 23, 0},
        {108, true,  6, "Round Trip Latency MC1 CH1 R7", 0x1e824u, true, false, 24, 31, 0}
    };
    return kRows;
}

std::string formatZ790TimingsAdlText(const std::vector<std::uint64_t> &values,
                                     bool isDdr5,
                                     const std::string &ddr5Tail,
                                     const std::string &ddr4Mr0,
                                     const std::string &ddr4Mr1,
                                     const std::string &ddr4Misc) {
    const auto &rows = z790TimingsAdlRows();
    if (values.size() != rows.size()) return {};

    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    const std::string sep(93u, '=');
    unsigned prevSection = 0u;

    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (i > 0u && rows[i].section != prevSection) {
            ss << '\n' << sep << "\n\n";
        }
        prevSection = rows[i].section;
        ss << std::left << std::setw(50) << rows[i].label << values[i] << '\n';
    }

    ss << "\n\n";
    if (isDdr5) {
        ss << ddr5Tail;
    } else if (!ddr4Mr0.empty() || !ddr4Mr1.empty() || !ddr4Misc.empty()) {
        ss << ddr4Mr0 << ddr4Mr1 << std::string(98u, '-') << "Misc Registers: " << ddr4Misc;
    }
    return ss.str();
}

Z790TimingsAdlResult executeZ790TimingsAdl(R8LowLevelBus &bus,
                                           const Z790TimingsAdlConfig &config,
                                           R8IntelExecutionMode mode) {
    Z790TimingsAdlResult res;
    res.mchbar = 0xfed10000ULL;
    res.savedScrollV = config.initialScrollV;
    res.savedScrollH = config.initialScrollH;

    const std::uint32_t allowedGen = config.isArl
                                         ? static_cast<std::uint32_t>(kIntelGenArl)
                                         : static_cast<std::uint32_t>(kIntelGenAdlRpl | kIntelGenRkl);
    const int cpuRc = r8RequireIntelGen(bus, allowedGen);
    if (cpuRc != 0) {
        res.error = cpuRc;
        return res;
    }

    // Step 1: MCHBAR PCI probe (0x4660 -> 0x4668 -> 0x4648 -> 00:00.0).
    if (config.isAdl || config.isArl) {
        std::uint32_t vidDid = 0;
        const int rcId = bus.pciRead(0, 0, 0, 0x00u, 4, vidDid);
        if (rcId != 0 && mode == R8IntelExecutionMode::SafeHardwareWrite) {
            res.error = rcId;
            return res;
        }
        const auto vid = static_cast<std::uint16_t>(vidDid & 0xffffu);
        const auto did = static_cast<std::uint16_t>((vidDid >> 16) & 0xffffu);
        if (vidDid != 0u) {
            if (vid != 0x8086u) {
                res.error = -ENODEV;
                return res;
            }
            if (config.isArl) {
                if (did < 0x7D00u || did > 0x7FFFu) {
                    res.error = -ENODEV;
                    return res;
                }
            } else {
                const bool isAdlRplRkl =
                    (did >= 0x4600u && did <= 0x467Fu) ||
                    (did >= 0xA700u && did <= 0xA780u) ||
                    (did >= 0x4C00u && did <= 0x4C5Fu);
                if (!isAdlRplRkl) {
                    res.error = -ENODEV;
                    return res;
                }
            }
        }
        if (vid == 0x8086u && (did == 0x4660u || did == 0x4668u || did == 0x4648u)) {
            res.pciDeviceMatched = did;
        } else {
            res.pciDeviceMatched = did; // Host Bridge 00:00.0 fallback
        }
        std::uint32_t reg48 = 0;
        const int rc48 = bus.pciRead(0, 0, 0, 0x48u, 4, reg48);
        if (rc48 != 0) {
            if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
                res.error = rc48;
                return res;
            }
        } else if (mode == R8IntelExecutionMode::SafeHardwareWrite &&
                   vid == 0x8086u && did != 0u &&
                   (reg48 == 0u || reg48 == 0xffffffffu)) {
            res.error = -ENODEV;
            return res;
        } else if (reg48 != 0u) {
            res.mchbar = (mode == R8IntelExecutionMode::SafeHardwareWrite)
                             ? static_cast<std::uint64_t>(reg48 & ~1u)
                             : static_cast<std::uint64_t>(reg48 - 1u);
        }
    }

    // Step 2: 16-slot active bank detection probe (MC0 CH0/CH1 RTL registers).
    static const std::uint32_t kProbeOffsets[4] = {0xe020u, 0xe024u, 0xe820u, 0xe824u};
    res.selectedBank = 1u;
    res.bankDelta = 0x10000u;
    for (unsigned i = 0; i < 16u; ++i) {
        const std::uint32_t off = kProbeOffsets[i / 4u];
        const unsigned lo = (i % 4u) * 8u;
        const unsigned hi = lo + 7u;
        std::uint64_t raw = 0;
        const int rc = r8MmioRead(bus, res.mchbar, off, 4, raw);
        ++res.probeReads;
        ++res.totalMmioReads;
        if (rc != 0 && mode == R8IntelExecutionMode::SafeHardwareWrite) {
            res.error = rc;
            return res;
        }
        const std::uint32_t v = extractBits(static_cast<std::uint32_t>(raw & 0xffffffffu), lo, hi);
        if (v != 0xffu && v != 0x19u) {
            res.selectedBank = 0u;
            res.bankDelta = 0x00000u;
            break;
        }
    }

    // Step 3: Read all 109 rows.
    const auto &rows = z790TimingsAdlRows();
    res.values.assign(rows.size(), 0u);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &spec = rows[i];
        if (spec.absoluteMmio) {
            // Row 2: tRCD WR hardcoded 0xfedce000, fallback 0xfedde000 if byte==0xff.
            std::uint64_t raw = 0;
            int rc = bus.memRead(0xfedce000ULL, 4, raw);
            ++res.totalMmioReads;
            if (rc != 0 && mode == R8IntelExecutionMode::SafeHardwareWrite) {
                res.error = rc;
                return res;
            }
            std::uint32_t val = static_cast<std::uint32_t>((raw >> 24) & 0xffu);
            if (val == 0xffu) {
                raw = 0;
                rc = bus.memRead(0xfedde000ULL, 4, raw);
                ++res.totalMmioReads;
                res.trcdWrFallbackUsed = true;
                if (rc != 0 && mode == R8IntelExecutionMode::SafeHardwareWrite) {
                    res.error = rc;
                    return res;
                }
                val = static_cast<std::uint32_t>((raw >> 24) & 0xffu);
            }
            res.values[i] = val;
            continue;
        }

        if (i == 10u) {
            // Row 10: tRTP legacy bug (0xe004[26:19] == tRCD) vs Safe corrected (0xe000[19:13]).
            std::uint64_t rawLegacy = 0;
            int rc = r8MmioRead(bus, res.mchbar, 0xe004u + res.bankDelta, 4, rawLegacy);
            ++res.totalMmioReads;
            if (rc != 0 && mode == R8IntelExecutionMode::SafeHardwareWrite) {
                res.error = rc;
                return res;
            }
            res.trtpLegacyAliasValue = extractBits(static_cast<std::uint32_t>(rawLegacy & 0xffffffffu), 19u, 26u);
            if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
                std::uint64_t rawFixed = 0;
                rc = r8MmioRead(bus, res.mchbar, 0xe000u + res.bankDelta, 4, rawFixed);
                ++res.totalMmioReads;
                if (rc != 0) {
                    res.error = rc;
                    return res;
                }
                res.trtpCorrectedValue = extractBits(static_cast<std::uint32_t>(rawFixed & 0xffffffffu), 13u, 19u);
                res.trtpLegacyBugActive = false;
                res.values[i] = res.trtpCorrectedValue;
            } else {
                res.trtpLegacyBugActive = true;
                res.values[i] = res.trtpLegacyAliasValue;
            }
            continue;
        }

        const std::uint64_t off = spec.fixedOffset
                                      ? static_cast<std::uint64_t>(spec.bank0Offset)
                                      : static_cast<std::uint64_t>(spec.bank0Offset + res.bankDelta);
        std::uint64_t raw = 0;
        const int rc = r8MmioRead(bus, res.mchbar, off, 4, raw);
        ++res.totalMmioReads;
        if (rc != 0 && mode == R8IntelExecutionMode::SafeHardwareWrite) {
            res.error = rc;
            return res;
        }
        const std::uint32_t field = extractBits(static_cast<std::uint32_t>(raw & 0xffffffffu),
                                                spec.bitLo, spec.bitHi);
        res.values[i] = static_cast<std::uint64_t>(field) + spec.displayBias;
    }

    res.formattedText = formatZ790TimingsAdlText(
        res.values, config.isDdr5, config.ddr5TailText,
        config.ddr4ModeReg0, config.ddr4ModeReg1, config.ddr4MiscTable);

    // Scrollbar quirk: FaithfulElfReplay restores ONLY vertical scrollbar (discards horizontal).
    res.restoredScrollV = res.savedScrollV;
    res.restoredScrollH = (mode == R8IntelExecutionMode::SafeHardwareWrite) ? res.savedScrollH : 0;
    return res;
}

// ===========================================================================
// 4. Z790 adl_timings (2 partials: numeric-editor, windows-report)
// ===========================================================================

const std::vector<Z790AdlTimingDescriptor> &z790AdlTimingsDescriptors() {
    static const std::vector<Z790AdlTimingDescriptor> kDesc = {
        { 0, "TCL",                              17u, 16, 22, 0, true,  false},
        { 1, "tRCD",                              7u, 19, 26, 0, true,  false},
        { 2, "tRP",                               6u,  0,  7, 0, true,  false},
        { 3, "tRAS",                              7u, 10, 18, 0, true,  false},
        { 4, "CMD Rate",                         23u,  3,  4, 1, true,  false},
        { 5, "tRRD_sg",                           8u,  9, 14, 0, true,  false},
        { 6, "tRRD_dg",                           8u, 15, 21, 0, true,  false},
        { 7, "tRFC",                              1u, 18, 30, 0, true,  false},
        { 8, "tREFi",                             1u,  0, 17, 0, true,  false},
        { 9, "tRTP",                              6u, 13, 19, 0, true,  false},
        {10, "tFAW",                              8u,  0,  8, 0, true,  false},
        {11, "tCKE",                             15u,  0,  6, 0, true,  false},
        {12, "tWCL",                             17u, 24, 31, 0, true,  false},
        {13, "tRDRD_sg",                          9u,  0,  6, 0, true,  false},
        {14, "tRDRD_dg",                          9u,  8, 14, 0, true,  false},
        {15, "tRDWR_sg",                         10u,  0,  7, 0, true,  false},
        {16, "tRDWR_dg",                         10u,  8, 15, 0, true,  false},
        {17, "tWRWR_sg",                         12u,  0,  6, 0, true,  false},
        {18, "tWRWR_dg",                         12u,  8, 14, 0, true,  false},
        {19, "tWRRD_sg",                         11u,  0,  8, 0, true,  false},
        {20, "tWRRD_dg",                         11u,  9, 17, 0, true,  false},
        {21, "tRDRD_dr",                          9u, 16, 23, 0, true,  false},
        {22, "tRDRD_dd",                          9u, 24, 31, 0, true,  false},
        {23, "tRDWR_dr",                         10u, 16, 23, 0, true,  false},
        {24, "tRDWR_dd",                         10u, 24, 31, 0, true,  false},
        {25, "tWRWR_dr",                         12u, 16, 22, 0, true,  false},
        {26, "tWRWR_dd",                         12u, 24, 31, 0, true,  false},
        {27, "tWRRD_dr",                         11u, 18, 24, 0, true,  false},
        {28, "tWRRD_dd",                         11u, 25, 31, 0, true,  false},
        {29, "tPRPDEN",                          16u, 27, 31, 0, true,  false},
        {30, "tRDPDEN",                          15u, 21, 28, 0, true,  false},
        {31, "tWRPDEN",                          16u,  0,  9, 0, true,  false},
        {32, "tCPDED",                           21u, 24, 28, 0, true,  false},
        {33, "tRPab_ext",                         6u,  8, 12, 0, false, false}, // omitted from dead names[41]
        {34, "tPPD",                              6u, 20, 23, 0, false, false}, // omitted from dead names[41]
        {35, "trefsbrd",                          8u, 24, 31, 0, false, false}, // omitted from dead names[41]
        {36, "Round Trip Latency R0",            13u,  0,  7, 0, true,  true},
        {37, "Round Trip Latency R1",            13u,  8, 15, 0, true,  true},
        {38, "Round Trip Latency R2",            13u, 16, 23, 0, true,  true},
        {39, "Round Trip Latency R3",            13u, 24, 31, 0, true,  true},
        {40, "Round Trip Latency R4",            14u,  0,  7, 0, true,  true},
        {41, "Round Trip Latency R5",            14u,  8, 15, 0, true,  true},
        {42, "Round Trip Latency R6",            14u, 16, 23, 0, true,  true},
        {43, "Round Trip Latency R7",            14u, 24, 31, 0, true,  true}
    };
    return kDesc;
}

const std::vector<const char *> &z790AdlTimingsDeadStoredNames() {
    static const std::vector<const char *> kNames = []() {
        std::vector<const char *> out;
        out.reserve(41u);
        for (const auto &d : z790AdlTimingsDescriptors()) {
            if (d.storedInDeadNamesVector) out.push_back(d.label);
        }
        return out;
    }();
    return kNames;
}

Z790AdlTimingsDeadNamesProof z790AdlTimingsDeadNamesProof() {
    Z790AdlTimingsDeadNamesProof p;
    p.storedNameCount = z790AdlTimingsDeadStoredNames().size();
    p.descriptorCount = z790AdlTimingsDescriptors().size();
    p.elfReadReferences = 0u;
    p.namesVectorIsWriteOnlyDead = true;
    p.omittedOrdinals = {{33u, 34u, 35u}};
    return p;
}

Z790AdlTimingsWindowsBoundary z790AdlTimingsWindowsBoundary() {
    Z790AdlTimingsWindowsBoundary b;
    b.edition = "linux-elf-verified";
    b.windowsPeFormatterVerified = false;
    b.toolExePresent = false;
    b.linuxRefreshVa = 0x6c61b0ULL;
    b.linuxPublishSiteVa = 0x6c6a72ULL;
    b.archivedPeRefreshRva = 0x50cf70ULL;
    b.archivedPePublishSiteRva = 0x50d2e8ULL;
    b.archivedPeComboSlotRva = 0x50be00ULL;
    b.archivedEvidenceSources = "docs/validation/r7-z790-c-rea.json;docs/validation/r7-z790-inventory.json";
    return b;
}

namespace {

int adlGetValFromMem2(R8LowLevelBus &bus, std::uint8_t idx, std::uint8_t target,
                      unsigned lo, unsigned hi, unsigned maxPolls, std::uint32_t &outVal) {
    outVal = 0;
    const std::uint32_t edxIn = 0x8000001eu |
                                (static_cast<std::uint32_t>(idx) << 8) |
                                (static_cast<std::uint32_t>(target) << 16);
    std::uint32_t eax = 0, edx = 0;
    const int rc = ocmbTransact(bus, 0u, 0u, edxIn, false, maxPolls, eax, edx);
    if (rc != 0) return rc;
    if ((edx & 0xffu) != 0u) return -ENODEV;
    outVal = extractBits(eax, lo, hi);
    return 0;
}

int adlRmwOcmbOne(R8LowLevelBus &bus, std::uint8_t idx, std::uint8_t target,
                  std::uint8_t sagv, unsigned lo, unsigned hi, std::uint32_t val,
                  R8IntelExecutionMode mode, unsigned maxPolls,
                  std::vector<Z790AdlTimingsOcmbOp> *log) {
    const std::uint32_t baseParams = (static_cast<std::uint32_t>(idx) << 8) |
                                     (static_cast<std::uint32_t>(target) << 16) |
                                     (static_cast<std::uint32_t>(sagv) << 20);
    std::uint32_t oldEax = 0, oldEdx = 0;
    const unsigned readPolls = (mode == R8IntelExecutionMode::FaithfulElfReplay)
                                   ? std::min(maxPolls, 100u)
                                   : maxPolls;
    int rc = ocmbTransact(bus, 0u, 0u, 0x8000001eu | baseParams, false, readPolls, oldEax, oldEdx);
    if (rc != 0) return rc;
    if (mode == R8IntelExecutionMode::SafeHardwareWrite && (oldEdx & 0xffu) != 0u) {
        return -ENODEV;
    }
    const std::uint32_t nextEax = insertBits(oldEax, lo, hi, val);
    if (mode == R8IntelExecutionMode::FaithfulElfReplay) {
        // Raw ELF (0x2422f5/0x2423b7/0x24246c): NEVER polls bit 31 after 0x8000001f writes.
        rc = ocmbWriteNoRead(bus, 0u, nextEax, 0x8000001fu | baseParams);
    } else {
        std::uint32_t wrEax = 0, wrEdx = 0;
        rc = ocmbTransact(bus, 0u, nextEax, 0x8000001fu | baseParams, false, maxPolls, wrEax, wrEdx);
        if (rc == 0 && (wrEdx & 0xffu) != 0u) return -ENODEV;
    }
    if (rc != 0) return rc;
    if (log) {
        Z790AdlTimingsOcmbOp op;
        op.ocmbIndex = idx;
        op.target = target;
        op.sagv = sagv;
        op.writtenValue = nextEax;
        log->push_back(op);
    }
    return 0;
}

int adlSetValToMem2(R8LowLevelBus &bus, std::uint8_t idx, std::uint8_t target,
                    unsigned lo, unsigned hi, std::uint32_t val,
                    unsigned sagvCount, R8IntelExecutionMode mode, unsigned maxPolls,
                    std::vector<Z790AdlTimingsOcmbOp> *log, bool &broadcastIssued) {
    broadcastIssued = false;
    const unsigned count = sagvCount == 0u ? 1u : sagvCount;
    // Exact setval_tomem2 order: sagv = 1..count-1, then sagv = 0.
    for (unsigned s = 1u; s < count; ++s) {
        const int rc = adlRmwOcmbOne(bus, idx, target, static_cast<std::uint8_t>(s),
                                     lo, hi, val, mode, maxPolls, log);
        if (rc != 0) return rc;
    }
    int rc = adlRmwOcmbOne(bus, idx, target, 0u, lo, hi, val, mode, maxPolls, log);
    if (rc != 0) return rc;
    // Extra target=0 broadcast write for all non-RTL timings (idx != 13 && idx != 14).
    if (idx != 13u && idx != 14u) {
        rc = adlRmwOcmbOne(bus, idx, 0u, 0u, lo, hi, val, mode, maxPolls, log);
        if (rc != 0) return rc;
        broadcastIssued = true;
    }
    return 0;
}

const char *adlChannelNameForTarget(std::uint8_t target) {
    switch (target) {
    case 1u: return "MC0 CH0";
    case 2u: return "MC1 CH0";
    case 3u: return "MC0 CH1";
    case 4u: return "MC1 CH1";
    default: return "MC? CH?";
    }
}

} // namespace

Z790AdlTimingsEditResult executeZ790AdlTimingsEdit(R8LowLevelBus &bus,
                                                   const Z790AdlTimingsEditRequest &req,
                                                   R8IntelExecutionMode mode) {
    Z790AdlTimingsEditResult res;
    if (req.ordinalText.empty() || req.valueText.empty()) {
        res.error = -EINVAL;
        res.dialogShown = true;
        res.dialogTitle = "Error";
        res.dialogBody = "Nothing to Write!";
        return res;
    }

    std::uint32_t ordinal = 0;
    std::uint32_t val = 0;
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        if (!parseStrictUInt32(req.ordinalText, ordinal) ||
            !parseStrictUInt32(req.valueText, val)) {
            res.error = -EINVAL;
            return res;
        }
    } else {
        ordinal = static_cast<std::uint32_t>(boardQtEditNumber(req.ordinalText, false));
        val = static_cast<std::uint32_t>(boardQtEditNumber(req.valueText, false));
    }

    const auto &descs = z790AdlTimingsDescriptors();
    if (ordinal >= descs.size() || req.channelSlot >= req.channelTargets.size()) {
        res.error = -ERANGE;
        res.outOfRangeTriggered = true;
        return res;
    }

    // Critical original ELF bug at 0x6c781b: compares ebx (channelSlot, 0..3) == 4
    // instead of r14 (ordinal) == 4, so CMD Rate (ordinal 4) never subtracts 1!
    if (mode == R8IntelExecutionMode::FaithfulElfReplay) {
        if (req.channelSlot <= 35u && req.channelSlot == 4u) {
            --val;
        } else if (ordinal == 4u) {
            res.cmdRateBugReproduced = true;
        }
    } else {
        if (ordinal == 4u) {
            if (val < 1u || val > 3u) {
                res.error = -EINVAL;
                return res;
            }
            val -= 1u;
            res.cmdRateBugFixed = true;
        }
    }

    const auto &desc = descs[ordinal];
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenAdlRpl);
    if (cpuRc != 0) {
        res.error = cpuRc;
        return res;
    }
    const std::uint8_t target = req.channelTargets[req.channelSlot];
    res.writtenFieldValue = val;
    const int rc = adlSetValToMem2(bus, desc.ocmbIndex, target, desc.bitLo, desc.bitHi, val,
                                   req.sagvCount, mode, req.maxOcmbPolls, &res.ocmbWrites,
                                   res.broadcastTargetZeroIssued);
    if (rc != 0) {
        res.error = rc;
        return res;
    }

    res.dialogShown = true;
    res.dialogTitle = "Write";
    res.dialogBody = "Applied!";
    res.refreshTriggered = true;
    return res;
}

std::string formatZ790AdlTimingsReport(R8LowLevelBus &bus,
                                       std::uint8_t target,
                                       unsigned maxOcmbPolls,
                                       int *errorOut) {
    if (errorOut) *errorOut = 0;
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenAdlRpl);
    if (cpuRc != 0) {
        if (errorOut) *errorOut = cpuRc;
        return {};
    }
    const auto &descs = z790AdlTimingsDescriptors();
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    const std::string ch = adlChannelNameForTarget(target);
    for (std::size_t i = 0; i < descs.size(); ++i) {
        const auto &d = descs[i];
        std::uint32_t raw = 0;
        const int rc = adlGetValFromMem2(bus, d.ocmbIndex, target, d.bitLo, d.bitHi, maxOcmbPolls, raw);
        if (rc != 0) {
            if (errorOut) *errorOut = rc;
            return {};
        }
        std::string label = d.label;
        if (d.isRtl) {
            label = "Round Trip Latency " + ch + " R" + std::to_string(i - 36u);
        }
        ss << i << " :  " << std::left << std::setw(30) << label << (raw + d.displayBias) << '\n';
    }
    return ss.str();
}

std::string saveZ790AdlMemProfileCsv(R8LowLevelBus &bus,
                                     const std::array<bool, 4> &chPresent,
                                     unsigned maxOcmbPolls,
                                     int *errorOut) {
    if (errorOut) *errorOut = 0;
    const int cpuRc = r8RequireIntelGen(bus, kIntelGenAdlRpl);
    if (cpuRc != 0) {
        if (errorOut) *errorOut = cpuRc;
        return {};
    }
    static const std::uint8_t kTargets[4] = {1u, 3u, 2u, 4u};
    const auto &descs = z790AdlTimingsDescriptors();
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    for (std::size_t i = 0; i < 4u; ++i) {
        ss << (chPresent[i] ? 1 : 0) << ',';
    }
    ss << '\n';
    for (std::size_t ch = 0; ch < 4u; ++ch) {
        if (!chPresent[ch]) continue;
        for (const auto &d : descs) {
            std::uint32_t raw = 0;
            const int rc = adlGetValFromMem2(bus, d.ocmbIndex, kTargets[ch], d.bitLo, d.bitHi,
                                             maxOcmbPolls, raw);
            if (rc != 0) {
                if (errorOut) *errorOut = rc;
                return {};
            }
            ss << raw << ',';
        }
        ss << '\n';
    }
    return ss.str();
}

int loadZ790AdlMemProfileCsv(R8LowLevelBus &bus,
                             const std::string &csv,
                             unsigned sagvCount,
                             R8IntelExecutionMode mode,
                             unsigned maxOcmbPolls,
                             std::size_t *writesOut) {
    if (writesOut) *writesOut = 0u;
    bool ok = false;
    const auto rows = parseCsvRows(csv, ok);
    if (!ok || rows.empty() || rows[0].size() < 4u) return -EINVAL;

    static const std::uint8_t kTargets[4] = {1u, 3u, 2u, 4u};
    std::vector<std::uint8_t> activeTargets;
    for (std::size_t i = 0; i < 4u; ++i) {
        if (rows[0][i] != 0.0) activeTargets.push_back(kTargets[i]);
    }
    if (rows.size() < 1u + activeTargets.size()) return -EINVAL;

    const int cpuRc = r8RequireIntelGen(bus, kIntelGenAdlRpl);
    if (cpuRc != 0) return cpuRc;

    const auto &descs = z790AdlTimingsDescriptors();
    std::size_t totalWrites = 0;
    for (std::size_t idx = 0; idx < activeTargets.size(); ++idx) {
        const auto &vals = rows[1u + idx];
        if (vals.size() < descs.size()) return -EINVAL;
        for (std::size_t d = 0; d < descs.size(); ++d) {
            const double rawVal = vals[d];
            if (!std::isfinite(rawVal) || rawVal < 0.0 ||
                rawVal > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
                return -EINVAL;
            }
            std::vector<Z790AdlTimingsOcmbOp> ops;
            bool bcast = false;
            const auto v = static_cast<std::uint32_t>(rawVal);
            const int rc = adlSetValToMem2(bus, descs[d].ocmbIndex, activeTargets[idx],
                                           descs[d].bitLo, descs[d].bitHi, v,
                                           sagvCount, mode, maxOcmbPolls, &ops, bcast);
            if (rc != 0) return rc;
            totalWrites += ops.size();
        }
    }
    if (writesOut) *writesOut = totalWrites;
    return 0;
}

// ===========================================================================
// 5. Z790 intel_ctl (14 buttons + 29 domain_2 cases + 16-row profile.pro)
// ===========================================================================

const std::vector<const char *> &z790IntelCtlDomain2Names() {
    static const std::vector<const char *> kNames = {
        "PL1",                     // 0  (partial)
        "PL2",                     // 1  (partial)
        "TAU",                     // 2  (partial)
        "ICCMAX",                  // 3  (partial)
        "ICCMAX Unlimit",          // 4  (partial)
        "OCMB Final VF Ratio",     // 5  (recovered)
        "OCMB Max Per Core Ratio", // 6  (recovered)
        "OCMB Max Ring Ratio",     // 7  (recovered)
        "OCMB Max Atom Ratio",     // 8  (recovered)
        "Min Ring Ratio",          // 9  (recovered)
        "Max Ring Ratio",          // 10 (recovered)
        "OS Max Ratio",            // 11 (partial)
        "HWP Min Ratio",           // 12 (partial)
        "HWP Max Ratio",           // 13 (partial)
        "BCLK Aware",              // 14 (partial)
        "Disable Ring DownBin",    // 15 (partial)
        "Disable TVB Clipping",    // 16 (partial)
        "Disable TVB V Opt",       // 17 (recovered)
        "Disable TVB Vmax Stress", // 18 (recovered)
        "FIVR Spread",             // 19 (Linux ELF ext)
        "FIVR FSW",                // 20 (Linux ELF ext)
        "IVR Faults Dis",          // 21 (Linux ELF ext, exact spelling)
        "IVR Eff Dis",             // 22 (Linux ELF ext, exact spelling)
        "PWR_PERF_PLTFRM_OVR",     // 23 (Linux ELF ext)
        "EE_TURBO_DIS",            // 24 (Linux ELF ext)
        "RTH_DIS",                 // 25 (Linux ELF ext)
        "VR_THERM_ALERT_DIS",      // 26 (Linux ELF ext)
        "DIS_RING_EE",             // 27 (Linux ELF ext)
        "HW_Guide_Sch"             // 28 (Linux ELF ext, exact spelling)
    };
    return kNames;
}

const std::vector<const char *> &z790IntelCtlVoltageDomains(bool hasAdditionalFivrRails) {
    static const std::vector<const char *> kDesktop6 = {
        "0 IA Core", "1 GT", "2 Ring", "3 GT Media", "4 System Agent", "5 L2 Atom"
    };
    static const std::vector<const char *> kExtended10 = {
        "0 IA Core", "1 GT", "2 Ring", "3 GT Media", "4 VCCCFN",
        "5 VCCIO", "6 VCCMDFIA", "7 VCCMDFI", "8 VCCDDRD", "9 VCCDDRA"
    };
    return hasAdditionalFivrRails ? kExtended10 : kDesktop6;
}

bool z790IntelCtlDomain2ShowsAuxCoreEdit(unsigned domain2Index) {
    return domain2Index == 5u;
}

namespace {

bool checkedDoubleToUint32(double v, std::uint32_t minV, std::uint32_t maxV, std::uint32_t &out) {
    if (!std::isfinite(v)) return false;
    if (v < static_cast<double>(minV) || v > static_cast<double>(maxV)) return false;
    out = static_cast<std::uint32_t>(v);
    return true;
}

bool checkedDoubleToInt32(double v, std::int32_t minV, std::int32_t maxV, std::int32_t &out) {
    if (!std::isfinite(v)) return false;
    if (v < static_cast<double>(minV) || v > static_cast<double>(maxV)) return false;
    out = static_cast<std::int32_t>(v);
    return true;
}

int wrRatioMaskedCore(R8LowLevelBus &bus, unsigned coreCpu, std::uint32_t ratio, unsigned maxPolls) {
    // ELF wrratio_masked (0x3861b0): OCMB 0x8000001c (GET) / 0x8000001d (SET) + bounded Q11 poll.
    std::uint32_t eax = 0, edx = 0;
    int rc = ocmbTransact(bus, coreCpu, 0u, 0x8000001cu, false, maxPolls, eax, edx);
    if (rc != 0) return rc;
    eax = (eax & 0xffffff00u) | (ratio & 0xffu);
    std::uint32_t outEax = 0, outEdx = 0;
    return ocmbTransact(bus, coreCpu, eax, 0x8000001du, false, maxPolls, outEax, outEdx);
}

int wr150MaxRatio(R8LowLevelBus &bus, unsigned cpu, std::uint32_t ratio, unsigned maxPolls) {
    std::uint32_t eax = 0, edx = 0;
    int rc = ocmbTransact(bus, cpu, 0u, 0x80000010u, false, maxPolls, eax, edx);
    if (rc != 0) return rc;
    eax = (eax & 0xffffff00u) | (ratio & 0xffu);
    return ocmbWriteNoRead(bus, cpu, eax, 0x80000011u);
}

int wr150MaxDomainRatio(R8LowLevelBus &bus, std::uint32_t readCmd, std::uint32_t writeCmd,
                        std::uint32_t ratio, unsigned maxPolls) {
    std::uint32_t eax = 0, edx = 0;
    int rc = ocmbTransact(bus, 0u, 0u, 0x80000000u | readCmd, false, maxPolls, eax, edx);
    if (rc != 0) return rc;
    eax = (eax & 0xffffff00u) | (ratio & 0xffu);
    return ocmbWriteNoRead(bus, 0u, eax, 0x80000000u | writeCmd);
}

int wr199AllCpus(R8LowLevelBus &bus, unsigned logicalCores, std::uint32_t ratio) {
    const std::uint64_t val = static_cast<std::uint64_t>(ratio & 0xffu) << 8;
    for (unsigned cpu = 0; cpu < logicalCores; ++cpu) {
        int rc = bus.msrWrite(cpu, 0x199u, val);
        if (rc != 0) return rc;
        rc = bus.clock().delayUs(1000u);
        if (rc != 0) return rc;
    }
    return 0;
}

int wrHwpMinOrMax(R8LowLevelBus &bus, unsigned logicalCores, std::uint32_t ratio, bool isMax) {
    for (unsigned cpu = 0; cpu < logicalCores; ++cpu) {
        std::uint64_t msr = 0;
        int rc = bus.msrRead(cpu, 0x774u, msr);
        if (rc != 0) return rc;
        auto lo = static_cast<std::uint32_t>(msr & 0xffffffffu);
        const auto hi = static_cast<std::uint32_t>((msr >> 32) & 0xffffffffu);
        if (isMax) {
            lo = (lo & 0xffff00ffu) | ((ratio & 0xffu) << 8);
        } else {
            lo = (lo & 0xffffff00u) | (ratio & 0xffu);
        }
        rc = bus.msrWrite(cpu, 0x774u, (static_cast<std::uint64_t>(hi) << 32) | lo);
        if (rc != 0) return rc;
    }
    return 0;
}

int rmwMsrBit(R8LowLevelBus &bus, std::uint32_t reg, std::uint64_t mask, bool setBit) {
    std::uint64_t msr = 0;
    const int rc = bus.msrRead(0u, reg, msr);
    if (rc != 0) return rc;
    if (setBit) msr |= mask;
    else msr &= ~mask;
    return bus.msrWrite(0u, reg, msr);
}

int pack8BytesMsrWrite(R8LowLevelBus &bus, std::uint32_t reg, const std::array<std::uint8_t, 8> &bytes) {
    std::uint64_t packed = 0;
    for (std::size_t i = 0; i < 8u; ++i) {
        packed |= (static_cast<std::uint64_t>(bytes[i]) << (i * 8u));
    }
    return bus.msrWrite(0u, reg, packed);
}

int patchAdlAvx(R8LowLevelBus &bus, std::uint32_t avxOffset) {
    const std::uint32_t eax = ((avxOffset & 0x1fu) << 5) | 0x400u;
    return ocmbWriteNoRead(bus, 0u, eax, 0x8000001bu);
}

int applyBclkTarget(R8LowLevelBus &bus, R8EcTransport *ec, R8SmbusI2cTransport *smbus,
                    Z790IntelCtlPlatformState &plat, double targetBclk, double targetPcie,
                    bool pcieParseOk, R8IntelExecutionMode mode,
                    bool &usedInternal, bool &usedExternal,
                    std::size_t &fd0Steps, std::size_t &fd1Steps,
                    std::vector<std::string> &opsLog) {
    usedInternal = false;
    usedExternal = false;
    fd0Steps = 0u;
    fd1Steps = 0u;
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        if (!std::isfinite(targetBclk) || targetBclk <= 0.0 || targetBclk > 500.0) return -EINVAL;
    } else {
        if (!std::isfinite(targetBclk) || targetBclk < 0.0 || targetBclk > 500.0) return -EINVAL;
    }

    std::uint32_t eax = 0, edx = 0;
    int rc = ocmbTransact(bus, 0u, 0u, 0x80000005u, true, plat.maxOcmbPolls, eax, edx);
    if (rc != 0) return rc;
    const float ocmbBclk = static_cast<float>(eax) / 1000.0f;

    if (ocmbBclk == 0.0f) {
        // Branch A: Internal ADL BCLK via OCMB 0x22/0x23 [20:0] = (int32_t)(targetBclk * 1000.0).
        usedInternal = true;
        std::uint32_t curEax = 0, curEdx = 0;
        rc = ocmbTransact(bus, 0u, 0u, 0x80000022u, false, plat.maxOcmbPolls, curEax, curEdx);
        if (rc != 0) return rc;
        const auto khz = static_cast<std::uint32_t>(static_cast<std::int32_t>(targetBclk * 1000.0));
        const std::uint32_t nextEax = insertBits(curEax, 0u, 20u, khz);
        rc = ocmbWriteNoRead(bus, 0u, nextEax, 0x80000023u);
        if (rc != 0) return rc;
        opsLog.push_back("ocmb_bclk_0x23=" + std::to_string(khz));
        return 0;
    }

    // Branch B: External EC SMBus clockgen 0xd2 (0.1 MHz steps, 10 ms delay/step).
    usedExternal = true;
    if (plat.isMaximus) {
        if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
            if (!pcieParseOk || !std::isfinite(targetPcie) || targetPcie <= 0.0 || targetPcie > 500.0) {
                return -EINVAL;
            }
        } else if (!std::isfinite(targetPcie) || targetPcie < 0.0 || targetPcie > 500.0) {
            return -EINVAL;
        }
    }
    if (!ec || !smbus) return -ENODEV;
    static const std::size_t kMaxRampSteps = 10000u;
    const auto rampFd = [&](std::uint8_t cmd, double &curFreq, double dstFreq, std::size_t &stepsOut) -> int {
        if (!std::isfinite(curFreq) || !std::isfinite(dstFreq) ||
            curFreq < 0.0 || curFreq > 500.0 || dstFreq < 0.0 || dstFreq > 500.0) {
            return -EINVAL;
        }
        const double stepSize = 0.1;
        const long long curTenthsLl = std::llround(curFreq * 10.0);
        const long long dstTenthsLl = std::llround(dstFreq * 10.0);
        const long long delta = (dstTenthsLl >= curTenthsLl) ? (dstTenthsLl - curTenthsLl)
                                                            : (curTenthsLl - dstTenthsLl);
        if (delta > static_cast<long long>(kMaxRampSteps)) return -ERANGE;
        long long t = curTenthsLl;
        while (t != dstTenthsLl) {
            t += (t < dstTenthsLl) ? 1 : -1;
            const double freq = static_cast<double>(t) * stepSize;
            const int wrc = writeClockgenFd(*ec, *smbus, cmd, freq);
            if (wrc != 0) return wrc;
            const int drc = bus.clock().delayUs(10000u);
            if (drc != 0) return drc;
            curFreq = freq;
            ++stepsOut;
        }
        return 0;
    };

    rc = rampFd(0xe0u, plat.currentFd0Mhz, targetBclk, fd0Steps);
    if (rc != 0) return rc;
    opsLog.push_back("cg_0xd2_fd0_steps=" + std::to_string(fd0Steps));

    if (plat.isMaximus) {
        rc = rampFd(0xf0u, plat.currentFd1Mhz, targetPcie, fd1Steps);
        if (rc != 0) return rc;
        opsLog.push_back("cg_0xd2_fd1_steps=" + std::to_string(fd1Steps));
    }
    return 0;
}

int writePerCoreVoltageTargetRatio(R8LowLevelBus &bus, unsigned coreCpu,
                                   std::uint32_t mv, bool overrideMode,
                                   std::int32_t offsetMv, std::uint32_t ratio,
                                   bool sevenArgPath, bool isArlOrNvl,
                                   unsigned maxPolls, std::vector<std::string> &opsLog) {
    std::uint32_t eax = 0, edx = 0;
    int rc = ocmbTransact(bus, coreCpu, 0u, 0x80000010u, false, maxPolls, eax, edx);
    if (rc != 0) return rc;
    if (sevenArgPath) {
        rc = bus.clock().delayUs(2000u);
        if (rc != 0) return rc;
    }

    const std::uint32_t clampedMv = (mv > 4000u) ? 4000u : mv;
    std::int32_t codeV = static_cast<std::int32_t>(static_cast<double>(clampedMv) / 0.9766129 + 1.0);
    if (codeV < 0) codeV = 0;
    if (codeV > 4095) codeV = 4095;
    const std::int64_t scaledOff = static_cast<std::int64_t>(offsetMv) * INT64_C(1024000);
    const std::uint32_t offBits = static_cast<std::uint32_t>(scaledOff / INT64_C(1000000)) & 0x3ffu;
    const std::uint32_t offSign = (scaledOff < INT64_C(-999999)) ? 1u : 0u;

    const auto packEax = [&](std::int32_t vCode) -> std::uint32_t {
        std::uint32_t v = (ratio & 0xffu);
        v |= (static_cast<std::uint32_t>(vCode) & 0xfffu) << 8;
        if (overrideMode) v |= (1u << 20);
        v |= (offBits << 21);
        if (offSign != 0u) v |= 0x80000000u;
        return v;
    };

    if (!isArlOrNvl) {
        // Desktop double-write of 0x80000011.
        const std::uint32_t payload = packEax(codeV);
        rc = ocmbWriteNoRead(bus, coreCpu, payload, 0x80000011u);
        if (rc != 0) return rc;
        rc = ocmbWriteNoRead(bus, coreCpu, payload, 0x80000011u);
        if (rc != 0) return rc;
        opsLog.push_back("pc_volt_double_wr cpu=" + std::to_string(coreCpu) +
                         (sevenArgPath ? " 7arg" : " 6arg"));
        return 0;
    }

    // NVL/GNR-SP retry loop on status 0x04 / 0x12 (bounded by codeV >= 10).
    for (unsigned attempt = 0; attempt < 32u; ++attempt) {
        const std::uint32_t payload = packEax(codeV);
        std::uint32_t rEax = 0, rEdx = 0;
        rc = ocmbTransact(bus, coreCpu, payload, 0x80000011u, false, maxPolls, rEax, rEdx);
        if (rc != 0) return rc;
        const std::uint8_t status = static_cast<std::uint8_t>(rEdx & 0xffu);
        if (status != 0x04u && status != 0x12u) {
            opsLog.push_back("pc_volt_nvl_ok cpu=" + std::to_string(coreCpu) +
                             " attempts=" + std::to_string(attempt + 1u));
            return 0;
        }
        if (codeV < 10) break;
        codeV -= 10;
    }
    return -EIO;
}

} // namespace

Z790IntelCtlDomain2Result executeZ790IntelCtlDomain2(R8LowLevelBus &bus,
                                                     const Z790IntelCtlPlatformState &plat,
                                                     const Z790IntelCtlDomain2Request &req,
                                                     R8IntelExecutionMode mode) {
    Z790IntelCtlDomain2Result res;
    res.domain2Index = req.domain2Index;
    res.refreshCalled = false;

    const auto &names = z790IntelCtlDomain2Names();
    if (req.domain2Index >= names.size()) {
        res.error = -EINVAL;
        return res;
    }
    res.settingName = names[req.domain2Index];

    if (req.valueText.empty()) {
        res.error = -EINVAL;
        res.dialogShown = true;
        res.dialogTitle = "Error";
        res.dialogBody = "Nothing to Write!";
        return res;
    }

    std::uint32_t val = 0;
    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        if (!parseStrictUInt32(req.valueText, val)) {
            res.error = -EINVAL;
            return res;
        }
    } else {
        val = static_cast<std::uint32_t>(boardQtEditNumber(req.valueText, false));
    }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) {
        res.error = cpuRc;
        return res;
    }

    int rc = 0;
    switch (req.domain2Index) {
    case 0u: { // PL1 -> MSR 0x610 eax[14:0]
        std::uint64_t msr = 0;
        rc = bus.msrRead(0u, 0x610u, msr);
        if (rc == 0) {
            auto lo = static_cast<std::uint32_t>(msr & 0xffffffffu);
            const auto hi = static_cast<std::uint32_t>((msr >> 32) & 0xffffffffu);
            lo = (lo & 0xffff8000u) | (val & 0x7fffu);
            rc = bus.msrWrite(0u, 0x610u, (static_cast<std::uint64_t>(hi) << 32) | lo);
            res.opsLog.push_back("msr610_pl1=" + std::to_string(val & 0x7fffu));
        }
        break;
    }
    case 1u: { // PL2 -> MSR 0x610 edx[14:0]
        std::uint64_t msr = 0;
        rc = bus.msrRead(0u, 0x610u, msr);
        if (rc == 0) {
            const auto lo = static_cast<std::uint32_t>(msr & 0xffffffffu);
            auto hi = static_cast<std::uint32_t>((msr >> 32) & 0xffffffffu);
            hi = (hi & 0xffff8000u) | (val & 0x7fffu);
            rc = bus.msrWrite(0u, 0x610u, (static_cast<std::uint64_t>(hi) << 32) | lo);
            res.opsLog.push_back("msr610_pl2=" + std::to_string(val & 0x7fffu));
        }
        break;
    }
    case 2u: { // TAU -> FaithfulElfReplay: BUG edx[23:17] (PL2 window); SafeHardwareWrite: eax[23:17] (PL1 window)
        std::uint64_t msr = 0;
        rc = bus.msrRead(0u, 0x610u, msr);
        if (rc == 0) {
            auto lo = static_cast<std::uint32_t>(msr & 0xffffffffu);
            auto hi = static_cast<std::uint32_t>((msr >> 32) & 0xffffffffu);
            if (mode == R8IntelExecutionMode::FaithfulElfReplay) {
                hi = (hi & 0xff01ffffu) | ((val & 0x7fu) << 17);
                res.tauPl2WindowBugReproduced = true;
                res.opsLog.push_back("msr610_tau_bug_edx=" + std::to_string(val & 0x7fu));
            } else {
                lo = (lo & 0xff01ffffu) | ((val & 0x7fu) << 17);
                res.tauPl1WindowFixed = true;
                res.opsLog.push_back("msr610_tau_safe_eax=" + std::to_string(val & 0x7fu));
            }
            rc = bus.msrWrite(0u, 0x610u, (static_cast<std::uint64_t>(hi) << 32) | lo);
        }
        break;
    }
    case 3u: { // ICCMAX -> OCMB 0x16/0x17 [9:0] with usleep(1000)
        std::uint32_t eax = 0, edx = 0;
        rc = ocmbTransact(bus, 0u, 0u, 0x80000016u, true, plat.maxOcmbPolls, eax, edx);
        if (rc == 0) {
            eax = (eax & 0xfffffc00u) | (val & 0x3ffu);
            rc = ocmbWriteNoRead(bus, 0u, eax, 0x80000017u);
            res.opsLog.push_back("ocmb17_iccmax=" + std::to_string(val & 0x3ffu));
        }
        break;
    }
    case 4u: { // ICCMAX Unlimit -> OCMB 0x16/0x17 bit 31 with usleep(1000)
        std::uint32_t eax = 0, edx = 0;
        rc = ocmbTransact(bus, 0u, 0u, 0x80000016u, true, plat.maxOcmbPolls, eax, edx);
        if (rc == 0) {
            eax = (eax & 0x7fffffffu) | ((val & 1u) << 31);
            rc = ocmbWriteNoRead(bus, 0u, eax, 0x80000017u);
            res.opsLog.push_back("ocmb17_iccmax_unlimit=" + std::to_string(val & 1u));
        }
        break;
    }
    case 5u: { // OCMB Final VF Ratio (pre-switch: SKIPS "Applied!" dialog!)
        if (mode == R8IntelExecutionMode::SafeHardwareWrite && val > 255u) {
            res.error = -EINVAL;
            res.dialogShown = false;
            return res;
        }
        if (req.auxCoreEditText.empty()) {
            rc = ocmbRmwBit(bus, 0u, 0x14u, 0x15u, 0x08u, false, false, plat.maxOcmbPolls);
            if (rc == 0) rc = wr150MaxRatio(bus, 0u, val, plat.maxOcmbPolls);
            res.opsLog.push_back("ocmb_final_vf_global=" + std::to_string(val));
        } else {
            std::uint32_t core = 0;
            if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
                if (!parseStrictUInt32(req.auxCoreEditText, core) || core >= plat.physCores) {
                    res.error = -EINVAL;
                    res.dialogShown = false;
                    return res;
                }
            } else {
                core = static_cast<std::uint32_t>(boardQtEditNumber(req.auxCoreEditText, false));
            }
            rc = ocmbRmwBit(bus, 0u, 0x14u, 0x15u, 0x08u, true, false, plat.maxOcmbPolls);
            if (rc == 0) rc = wr150MaxRatio(bus, core, val, plat.maxOcmbPolls);
            res.opsLog.push_back("ocmb_final_vf_core=" + std::to_string(core) + ":" + std::to_string(val));
        }
        res.error = rc;
        res.dialogShown = false; // Case 5 tail-calls and SKIPS "Applied!"
        return res;
    }
    case 6u: { // OCMB Max Per Core Ratio
        for (unsigned c = 0; c < plat.physCores && rc == 0; ++c) {
            rc = wrRatioMaskedCore(bus, c, val, plat.maxOcmbPolls);
        }
        res.opsLog.push_back("ocmb_per_core_ratio=" + std::to_string(val));
        break;
    }
    case 7u: { // OCMB Max Ring Ratio
        rc = wr150MaxDomainRatio(bus, 0x210u, 0x211u, val, plat.maxOcmbPolls);
        res.opsLog.push_back("ocmb_ring_ratio=" + std::to_string(val));
        break;
    }
    case 8u: { // OCMB Max Atom Ratio
        rc = wr150MaxDomainRatio(bus, 0x510u, 0x511u, val, plat.maxOcmbPolls);
        res.opsLog.push_back("ocmb_atom_ratio=" + std::to_string(val));
        break;
    }
    case 9u: { // Min Ring Ratio -> MSR 0x620[15:8]
        std::uint64_t msr = 0;
        rc = bus.msrRead(0u, 0x620u, msr);
        if (rc == 0) {
            auto lo = static_cast<std::uint32_t>(msr & 0xffffffffu);
            const auto hi = static_cast<std::uint32_t>((msr >> 32) & 0xffffffffu);
            lo = (lo & 0xffff00ffu) | ((val & 0xffu) << 8);
            rc = bus.msrWrite(0u, 0x620u, (static_cast<std::uint64_t>(hi) << 32) | lo);
            res.opsLog.push_back("msr620_min_ring=" + std::to_string(val & 0xffu));
        }
        break;
    }
    case 10u: { // Max Ring Ratio -> MSR 0x620[7:0]
        std::uint64_t msr = 0;
        rc = bus.msrRead(0u, 0x620u, msr);
        if (rc == 0) {
            auto lo = static_cast<std::uint32_t>(msr & 0xffffffffu);
            const auto hi = static_cast<std::uint32_t>((msr >> 32) & 0xffffffffu);
            lo = (lo & 0xffffff00u) | (val & 0xffu);
            rc = bus.msrWrite(0u, 0x620u, (static_cast<std::uint64_t>(hi) << 32) | lo);
            res.opsLog.push_back("msr620_max_ring=" + std::to_string(val & 0xffu));
        }
        break;
    }
    case 11u: { // OS Max Ratio -> Wr199 across logicalCores
        rc = wr199AllCpus(bus, plat.logicalCores, val);
        res.opsLog.push_back("msr199_os_max=" + std::to_string(val & 0xffu));
        break;
    }
    case 12u: { // HWP Min Ratio -> MSR 0x774[7:0]
        rc = wrHwpMinOrMax(bus, plat.logicalCores, val, false);
        res.opsLog.push_back("msr774_hwp_min=" + std::to_string(val & 0xffu));
        break;
    }
    case 13u: { // HWP Max Ratio -> MSR 0x774[15:8]
        rc = wrHwpMinOrMax(bus, plat.logicalCores, val, true);
        res.opsLog.push_back("msr774_hwp_max=" + std::to_string(val & 0xffu));
        break;
    }
    case 14u: { // BCLK Aware -> OCMB 0x14/0x15 bit 2
        rc = ocmbRmwBit(bus, 0u, 0x14u, 0x15u, 0x04u, val != 0u, false, plat.maxOcmbPolls);
        res.opsLog.push_back("ocmb15_bclk_aware=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    case 15u: { // Disable Ring DownBin -> OCMB 0x18/0x19 bit 1 + usleep(1000)
        rc = ocmbRmwBit(bus, 0u, 0x18u, 0x19u, 0x02u, val != 0u, true, plat.maxOcmbPolls);
        res.opsLog.push_back("ocmb19_dis_ring_downbin=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    case 16u: { // Disable TVB Clipping -> inverted polarity call set_tvb_clip(val == 0)
        // set_tvb_clip(false) SETS bit 2; set_tvb_clip(true) CLEARS bit 2.
        // Therefore val != 0 ("Disable = 1") SETS bit 2, val == 0 CLEARS bit 2.
        const bool enableClippingArg = (val == 0u);
        const bool setBit2 = !enableClippingArg;
        res.tvbClippingInvertedPolarity = true;
        rc = ocmbRmwBit(bus, 0u, 0x18u, 0x19u, 0x04u, setBit2, false, plat.maxOcmbPolls);
        res.opsLog.push_back("ocmb19_tvb_clip_bit2=" + std::to_string(setBit2 ? 1 : 0));
        break;
    }
    case 17u: { // Disable TVB V Opt: Dual-SET AND Dual-CLEAR (0x872a30 / 0x872dd6 -> 0x872b59)
        const bool flag = (val != 0u);
        rc = ocmbRmwBit(bus, 0u, 0x18u, 0x19u, 0x08u, flag, false, plat.maxOcmbPolls);
        if (rc == 0) {
            rc = ocmbRmwBit(bus, 0u, 0x18u, 0x19u, 0x10u, flag, false, plat.maxOcmbPolls);
            res.tvbVOptDualToggleTriggered = true;
        }
        res.opsLog.push_back("ocmb19_tvb_vopt_dual=" + std::to_string(flag ? 1 : 0));
        break;
    }
    case 18u: { // Disable TVB Vmax Stress -> OCMB 0x18/0x19 bit 4
        rc = ocmbRmwBit(bus, 0u, 0x18u, 0x19u, 0x10u, val != 0u, false, plat.maxOcmbPolls);
        res.opsLog.push_back("ocmb19_tvb_vmax=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    case 19u: { // FIVR Spread -> MCHBAR + 0x5a08 RMW (old & ~0xff) | (val & 0xff) | 0x100
        std::uint64_t mchbar = 0;
        rc = resolveHostBridgeMchbar(bus, false, mode, mchbar);
        if (rc == 0) {
            std::uint64_t old = 0;
            rc = r8MmioRead(bus, mchbar, 0x5a08u, 4, old);
            if (rc == 0) {
                const std::uint32_t next = (static_cast<std::uint32_t>(old) & 0xffffff00u) |
                                           (val & 0xffu) | 0x100u;
                rc = r8MmioWrite(bus, mchbar, 0x5a08u, 4, next);
                res.opsLog.push_back("mmio_5a08=" + hexU32(next));
            }
        }
        break;
    }
    case 20u: { // FIVR FSW -> MCHBAR + 0x5a18 RMW (divisor 3.0 -> [22:16] & [13:11])
        std::uint64_t mchbar = 0;
        rc = resolveHostBridgeMchbar(bus, false, mode, mchbar);
        if (rc == 0) {
            std::uint64_t old = 0;
            rc = r8MmioRead(bus, mchbar, 0x5a18u, 4, old);
            if (rc == 0) {
                const auto u16 = static_cast<std::uint16_t>(val & 0xffffu);
                const auto t = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<double>(u16) / 3.0));
                const auto q = (((t * 2u) & 0x1fffeu) / 3u + 1u) >> 1;
                const auto code = static_cast<std::uint16_t>(q > 0x3ffu ? 0x3ffu : q);
                const std::uint32_t next = (static_cast<std::uint32_t>(old) & 0xff00c7ffu) |
                                           (static_cast<std::uint32_t>(code >> 3) << 16) |
                                           (static_cast<std::uint32_t>(code & 7u) << 11);
                rc = r8MmioWrite(bus, mchbar, 0x5a18u, 4, next);
                res.opsLog.push_back("mmio_5a18=" + hexU32(next));
            }
        }
        break;
    }
    case 21u: { // IVR Faults Dis -> OCMB 0x14/0x15 bit 0
        rc = ocmbRmwBit(bus, 0u, 0x14u, 0x15u, 0x01u, val != 0u, false, plat.maxOcmbPolls);
        res.opsLog.push_back("ocmb15_ivr_fault_dis=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    case 22u: { // IVR Eff Dis -> OCMB 0x14/0x15 bit 1
        rc = ocmbRmwBit(bus, 0u, 0x14u, 0x15u, 0x02u, val != 0u, false, plat.maxOcmbPolls);
        res.opsLog.push_back("ocmb15_ivr_eff_dis=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    case 23u: { // PWR_PERF_PLTFRM_OVR -> MSR 0x1fc bit 18
        rc = rmwMsrBit(bus, 0x1fcu, UINT64_C(0x00040000), val != 0u);
        res.opsLog.push_back("msr1fc_b18=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    case 24u: { // EE_TURBO_DIS -> MSR 0x1fc bit 19
        rc = rmwMsrBit(bus, 0x1fcu, UINT64_C(0x00080000), val != 0u);
        res.opsLog.push_back("msr1fc_b19=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    case 25u: { // RTH_DIS -> MSR 0x1fc bit 20
        rc = rmwMsrBit(bus, 0x1fcu, UINT64_C(0x00100000), val != 0u);
        res.opsLog.push_back("msr1fc_b20=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    case 26u: { // VR_THERM_ALERT_DIS -> MSR 0x1fc bit 24
        rc = rmwMsrBit(bus, 0x1fcu, UINT64_C(0x01000000), val != 0u);
        res.opsLog.push_back("msr1fc_b24=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    case 27u: { // DIS_RING_EE -> MSR 0x1fc bit 25
        rc = rmwMsrBit(bus, 0x1fcu, UINT64_C(0x02000000), val != 0u);
        res.opsLog.push_back("msr1fc_b25=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    case 28u: { // HW_Guide_Sch -> MSR 0x17d1 bit 0
        rc = rmwMsrBit(bus, 0x17d1u, UINT64_C(0x00000001), val != 0u);
        res.opsLog.push_back("msr17d1_b0=" + std::to_string(val != 0u ? 1 : 0));
        break;
    }
    default:
        rc = -EINVAL;
        break;
    }

    res.error = rc;
    if (rc == 0) {
        res.dialogShown = true;
        res.dialogTitle = "Write";
        res.dialogBody = "Applied!";
    }
    return res;
}

std::string serializeZ790IntelCtlProfileCsv(const Z790IntelCtlProfileData &profile) {
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    const auto emitArr8 = [&](const std::array<double, 8> &a) {
        for (double v : a) ss << v << ',';
        ss << '\n';
    };
    const auto emitVec = [&](const std::vector<double> &v) {
        if (v.empty()) ss << "0,";
        else for (double x : v) ss << x << ',';
        ss << '\n';
    };

    emitArr8(profile.pCoreRatios); // Row 0
    emitArr8(profile.pCoreCounts); // Row 1
    emitArr8(profile.eCoreRatios); // Row 2
    emitArr8(profile.eCoreCounts); // Row 3
    ss << profile.bclkMhz << ',' << profile.pcieMhz << ",\n"; // Row 4
    emitVec(profile.perCoreRatios);     // Row 5
    emitVec(profile.perCoreVoltagesMv); // Row 6
    emitVec(profile.perCoreOverrides);  // Row 7
    emitVec(profile.perCoreOffsetsMv);  // Row 8
    ss << profile.syncLockFlag << ",\n"; // Row 9
    ss << profile.cacheRatio620[0] << ',' << profile.cacheRatio620[1] << ",\n"; // Row 10
    ss << profile.ringOcmb210[0] << ',' << profile.ringOcmb210[1] << ",\n";     // Row 11
    ss << profile.tvbOcmb018[0] << ',' << profile.tvbOcmb018[1] << ",\n";       // Row 12
    emitVec(profile.coreVfOffsetsMv); // Row 13
    emitVec(profile.ringVfOffsetsMv); // Row 14
    if (profile.octvbTuples.empty()) {
        ss << "0,\n"; // Row 15 placeholder
    } else {
        for (const auto &tup : profile.octvbTuples) {
            for (double x : tup) ss << x << ',';
        }
        ss << '\n';
    }
    return ss.str();
}

Z790IntelCtlProfileLoadResult executeZ790IntelCtlLoadProfile(R8LowLevelBus &bus,
                                                             R8EcTransport *ec,
                                                             R8SmbusI2cTransport *smbus,
                                                             Z790IntelCtlPlatformState &plat,
                                                             const std::string &csv,
                                                             R8IntelExecutionMode mode) {
    Z790IntelCtlProfileLoadResult res;
    bool ok = false;
    const auto rows = parseCsvRows(csv, ok);
    if (!ok) {
        res.error = -EINVAL;
        return res;
    }

    if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
        if (rows.size() < 16u || rows[0].size() < 8u || rows[1].size() < 8u ||
            rows[2].size() < 8u || rows[3].size() < 8u || rows[4].size() < 2u ||
            rows[9].empty() || rows[10].size() < 2u || rows[11].size() < 2u ||
            rows[12].size() < 2u) {
            res.error = -EINVAL;
            return res;
        }
    } else {
        // FaithfulElfReplay reproduces the exact rows.size() > 9 bug!
        if (rows.size() <= 9u) {
            res.error = -EINVAL;
            return res;
        }
    }

    const int cpuRc = r8RequireIntelCpu(bus);
    if (cpuRc != 0) {
        res.error = cpuRc;
        return res;
    }

    // Safety pre-drop of ratios to 35 (0x23) before applying profile rows.
    const std::array<std::uint8_t, 8> drop35{{35u, 35u, 35u, 35u, 35u, 35u, 35u, 35u}};
    int rc = pack8BytesMsrWrite(bus, 0x1adu, drop35);
    if (rc != 0) {
        res.error = rc;
        return res;
    }
    res.opsLog.push_back("pre_drop_1ad=35");

    // Helper to check row bounds in FaithfulElfReplay (simulating std::vector::at(r) throw).
    const auto requireRow = [&](std::size_t r) -> bool {
        if (r >= rows.size()) {
            res.outOfRangeTriggered = true;
            res.outOfRangeRow = r;
            res.error = -ERANGE;
            return false;
        }
        return true;
    };

    // Rows 0..3: 1AD, 1AE, 650, 651
    const auto toByteArr = [](const std::vector<double> &r, std::array<std::uint8_t, 8> &a) -> bool {
        a.fill(0u);
        for (std::size_t i = 0; i < 8u && i < r.size(); ++i) {
            std::uint32_t u = 0u;
            if (!checkedDoubleToUint32(r[i], 0u, 255u, u)) return false;
            a[i] = static_cast<std::uint8_t>(u);
        }
        return true;
    };
    std::array<std::uint8_t, 8> rowArr{};
    if (!toByteArr(rows[0], rowArr)) { res.error = -EINVAL; return res; }
    rc = pack8BytesMsrWrite(bus, 0x1adu, rowArr);
    if (rc != 0) { res.error = rc; return res; }
    // Raw ELF (0x8777a4): Wr1AE is UNCONDITIONAL in Load Profile (is_adl check is after Wr1AE).
    if (!toByteArr(rows[1], rowArr)) { res.error = -EINVAL; return res; }
    rc = pack8BytesMsrWrite(bus, 0x1aeu, rowArr);
    if (rc != 0) { res.error = rc; return res; }
    if (plat.isAdl) {
        if (!toByteArr(rows[2], rowArr)) { res.error = -EINVAL; return res; }
        rc = pack8BytesMsrWrite(bus, 0x650u, rowArr);
        if (rc != 0) { res.error = rc; return res; }
        if (!toByteArr(rows[3], rowArr)) { res.error = -EINVAL; return res; }
        rc = pack8BytesMsrWrite(bus, 0x651u, rowArr);
        if (rc != 0) { res.error = rc; return res; }
    }

    // Row 4: BCLK / PCIe
    if (rows[4].size() >= 2u) {
        bool uInt = false, uExt = false;
        std::size_t s0 = 0, s1 = 0;
        rc = applyBclkTarget(bus, ec, smbus, plat, rows[4][0], rows[4][1], true, mode,
                             uInt, uExt, s0, s1, res.opsLog);
        if (rc != 0) { res.error = rc; return res; }
    }

    // Rows 5..8: per-core ratios/voltages/overrides/offsets
    const std::size_t nCores = std::min<std::size_t>(
        plat.physCores, std::min(std::min(rows[5].size(), rows[6].size()),
                                 std::min(rows[7].size(), rows[8].size())));
    for (std::size_t c = 0; c < nCores; ++c) {
        std::uint32_t ratio = 0u;
        std::uint32_t mv = 0u;
        std::int32_t offMv = 0;
        if (!checkedDoubleToUint32(rows[5][c], 0u, 255u, ratio) ||
            !checkedDoubleToUint32(rows[6][c], 0u, 4000u, mv) ||
            !std::isfinite(rows[7][c]) ||
            !checkedDoubleToInt32(rows[8][c], -1000, 1000, offMv)) {
            res.error = -EINVAL;
            return res;
        }
        const bool ovr = rows[7][c] != 0.0;
        if (c < plat.overrideChecked.size()) plat.overrideChecked[c] = ovr;
        rc = writePerCoreVoltageTargetRatio(
            bus, static_cast<unsigned>(c),
            mv, ovr, offMv, ratio,
            c < 2u, plat.isArlOrNvl, plat.maxOcmbPolls, res.opsLog);
        if (rc != 0) { res.error = rc; return res; }
    }

    // Row 9: checkBox_2
    if (!rows[9].empty()) {
        if (!std::isfinite(rows[9][0])) { res.error = -EINVAL; return res; }
        plat.syncLockChecked = (rows[9][0] != 0.0);
    }

    // Row 10: MSR 0x620[15:0]
    if (!requireRow(10u)) return res;
    if (rows[10].size() >= 2u) {
        std::uint32_t maxR = 0u;
        std::uint32_t minR = 0u;
        if (!checkedDoubleToUint32(rows[10][0], 0u, 255u, maxR) ||
            !checkedDoubleToUint32(rows[10][1], 0u, 255u, minR)) {
            res.error = -EINVAL;
            return res;
        }
        std::uint64_t msr = 0;
        rc = bus.msrRead(0u, 0x620u, msr);
        if (rc != 0) { res.error = rc; return res; }
        msr = (msr & ~UINT64_C(0xffff)) | static_cast<std::uint64_t>((minR << 8) | maxR);
        rc = bus.msrWrite(0u, 0x620u, msr);
        if (rc != 0) { res.error = rc; return res; }
    }

    // Row 11: Ring OCMB 0x80000211
    if (!requireRow(11u)) return res;
    if (rows[11].size() >= 2u) {
        std::uint32_t lo16 = 0u;
        std::uint32_t hi16 = 0u;
        if (!checkedDoubleToUint32(rows[11][0], 0u, 65535u, lo16) ||
            !checkedDoubleToUint32(rows[11][1], 0u, 65535u, hi16)) {
            res.error = -EINVAL;
            return res;
        }
        const std::uint32_t eax = lo16 | (hi16 << 16);
        rc = ocmbWriteNoRead(bus, 0u, eax, 0x80000211u);
        if (rc != 0) { res.error = rc; return res; }
    }

    // Row 12: TVB/DownBin OCMB 0x80000019 -- ORIGINAL BUG at 0x8770d1 forgets << 16 on row12[1]!
    if (!requireRow(12u)) return res;
    if (rows[12].size() >= 2u) {
        std::uint32_t lo16 = 0u;
        std::uint32_t hi16 = 0u;
        if (!checkedDoubleToUint32(rows[12][0], 0u, 65535u, lo16) ||
            !checkedDoubleToUint32(rows[12][1], 0u, 65535u, hi16)) {
            res.error = -EINVAL;
            return res;
        }
        std::uint32_t eax = 0;
        if (mode == R8IntelExecutionMode::FaithfulElfReplay) {
            eax = lo16 | hi16; // missing << 16 bug!
            res.row12ShiftBugReproduced = (hi16 != 0u);
        } else {
            eax = lo16 | (hi16 << 16);
            res.row12ShiftBugFixed = true;
        }
        res.row12WrittenEax = eax;
        rc = ocmbWriteNoRead(bus, 0u, eax, 0x80000019u);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("row12_ocmb19=" + hexU32(eax));
    }

    // Row 13: Core V/F point offsets (Wr_VFPoint_offset: OCMB 0x10/0x11)
    if (!requireRow(13u)) return res;
    for (std::size_t pt = 0; pt < rows[13].size(); ++pt) {
        std::int32_t mv = 0;
        if (!checkedDoubleToInt32(rows[13][pt], -1000, 1000, mv)) {
            res.error = -EINVAL;
            return res;
        }
        std::int32_t code = static_cast<std::int32_t>(static_cast<double>(mv) * 1.024);
        std::uint32_t eax = 0;
        if (mv < 0) {
            eax = 0x80000000u | ((static_cast<std::uint32_t>(code - 1) & 0x3ffu) << 21);
        } else {
            eax = (static_cast<std::uint32_t>(code) & 0x3ffu) << 21;
        }
        rc = ocmbWriteNoRead(bus, 0u, eax, 0x80000011u | (static_cast<std::uint32_t>(pt + 1u) << 16));
        if (rc != 0) { res.error = rc; return res; }
    }

    // Row 14: Ring V/F point offsets (Wr_VFPoint_offset_ring: OCMB 0x210/0x211, off-by-1 quirk)
    if (!requireRow(14u)) return res;
    for (std::size_t pt = 0; pt < rows[14].size(); ++pt) {
        std::int32_t mv = 0;
        if (!checkedDoubleToInt32(rows[14][pt], -1000, 1000, mv)) {
            res.error = -EINVAL;
            return res;
        }
        std::int32_t code = static_cast<std::int32_t>(static_cast<double>(mv) * 1.024);
        if (mode == R8IntelExecutionMode::FaithfulElfReplay && code > 0) {
            code -= 1;
        }
        const std::uint32_t eax = ((mv < 0) ? 0x80000000u : 0u) |
                                  ((static_cast<std::uint32_t>(code) & 0x3ffu) << 21);
        rc = ocmbWriteNoRead(bus, 0u, eax, 0x80000211u | (static_cast<std::uint32_t>(pt + 1u) << 16));
        if (rc != 0) { res.error = rc; return res; }
    }

    // Row 15: OC TVB 5-tuples applied 3 times (clamps tuple[2] <= 115, writes OCMB 0x25 twice w/ 3ms delay)
    if (!requireRow(15u)) return res;
    const std::size_t tupleCount = rows[15].size() / 5u;
    for (unsigned pass = 0; pass < 3u; ++pass) {
        for (std::size_t t = 0; t < tupleCount; ++t) {
            std::uint32_t idx = 0u, b3 = 0u, b1 = 0u, b0 = 0u, b2 = 0u;
            if (!checkedDoubleToUint32(rows[15][t * 5u + 0u], 0u, 255u, idx) ||
                !checkedDoubleToUint32(rows[15][t * 5u + 1u], 0u, 255u, b3) ||
                !checkedDoubleToUint32(rows[15][t * 5u + 2u], 0u, 255u, b1) ||
                !checkedDoubleToUint32(rows[15][t * 5u + 3u], 0u, 255u, b0) ||
                !checkedDoubleToUint32(rows[15][t * 5u + 4u], 0u, 255u, b2)) {
                res.error = -EINVAL;
                return res;
            }
            if (b1 > 115u) b1 = 115u; // clamp <= 0x73
            const std::uint32_t eax = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
            const std::uint32_t edx = 0x80000025u | (idx << 8);
            rc = ocmbWriteNoRead(bus, 0u, eax, edx);
            if (rc != 0) { res.error = rc; return res; }
            rc = bus.clock().delayUs(3000u);
            if (rc != 0) { res.error = rc; return res; }
            rc = ocmbWriteNoRead(bus, 0u, eax, edx);
            if (rc != 0) { res.error = rc; return res; }
        }
        ++res.octvbApplyPasses;
    }

    res.dialogShown = true;
    res.dialogTitle = "Profile";
    res.dialogBody = "Applied!";
    res.refreshCalled = true;
    return res;
}

Z790IntelCtlButtonResult executeZ790IntelCtlButton(R8LowLevelBus &bus,
                                                   R8EcTransport *ec,
                                                   R8SmbusI2cTransport *smbus,
                                                   Z790IntelCtlPlatformState &plat,
                                                   Z790IntelCtlButton button,
                                                   const Z790IntelCtlButtonInputs &in,
                                                   R8IntelExecutionMode mode) {
    Z790IntelCtlButtonResult res;
    res.button = button;

    switch (button) {
    case Z790IntelCtlButton::PushButton1: { // Apply Voltage
        const auto &doms = z790IntelCtlVoltageDomains(plat.hasAdditionalFivrRails);
        if (in.voltageDomainIndex >= doms.size()) {
            res.error = -EINVAL;
            return res;
        }
        double val = 0.0;
        if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
            if (!parseStrictDouble(in.voltageText, val)) {
                res.error = -EINVAL;
                return res;
            }
            if (in.voltageMode == Z790VoltageMode::Offset) {
                if (val < -2000.0 || val > 2000.0) {
                    res.error = -EINVAL;
                    return res;
                }
                const std::int32_t m = static_cast<std::int32_t>(val * 1.024);
                if (m < -1024 || m > 1023) {
                    res.error = -EINVAL;
                    return res;
                }
            } else {
                if (val < 0.0 || val > 5000.0) {
                    res.error = -EINVAL;
                    return res;
                }
                const std::int32_t code = static_cast<std::int32_t>(val / 0.9766129);
                if (code < 0 || code > 0xfff) {
                    res.error = -EINVAL;
                    return res;
                }
            }
        } else {
            val = boardQtToDouble(in.voltageText);
        }

        const int cpuRc = r8RequireIntelCpu(bus);
        if (cpuRc != 0) { res.error = cpuRc; return res; }

        int rc = ocmbRmwBit(bus, 0u, 0x14u, 0x15u, 0x08u, false, false, plat.maxOcmbPolls);
        if (rc != 0) { res.error = rc; return res; }

        const std::uint32_t domShift = (in.voltageDomainIndex & 0xffu) << 8;
        std::uint32_t eax = 0, edx = 0;
        const bool fixedSleep = (mode == R8IntelExecutionMode::FaithfulElfReplay);
        rc = ocmbTransact(bus, 0u, 0u, 0x80000010u | domShift, fixedSleep, plat.maxOcmbPolls, eax, edx);
        if (rc != 0) { res.error = rc; return res; }

        if (in.voltageMode == Z790VoltageMode::Offset) {
            const std::int32_t m = static_cast<std::int32_t>(val * 1.024);
            eax = (eax & 0x001fffffu) |
                  ((static_cast<std::uint32_t>(m) & 0x3ffu) << 21) |
                  ((val < 0.0) ? 0x80000000u : 0u);
        } else {
            // Exact IEEE-754 double constant at 0x1643450 (0x3fef4069b24b4147) = 0.9766129.
            std::int32_t code = static_cast<std::int32_t>(val / 0.9766129);
            if (code < 0) code = 0;
            eax = (eax & 0xffe000ffu) |
                  ((static_cast<std::uint32_t>(code) & 0xfffu) << 8) |
                  ((in.voltageMode == Z790VoltageMode::Manual) ? (1u << 20) : 0u);
        }

        rc = ocmbWriteNoRead(bus, 0u, eax, 0x80000011u | domShift);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("apply_voltage dom=" + std::to_string(in.voltageDomainIndex) +
                             " eax=" + hexU32(eax));
        res.dialogShown = true;
        res.dialogTitle = "Write";
        res.dialogBody = "Applied!";
        res.refreshCalled = false;
        return res;
    }

    case Z790IntelCtlButton::PushButton2: { // Apply Ratios
        auto validateArr8 = [](const std::array<std::string, 8> &src) -> bool {
            for (std::size_t i = 0; i < 8u; ++i) {
                std::uint32_t u = 0;
                if (!parseStrictUInt32(src[i], u) || u > 255u) return false;
            }
            return true;
        };
        if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
            if (!validateArr8(in.pRatios) ||
                ((plat.isAdl || plat.physCores > 8u) && !validateArr8(in.pCounts)) ||
                (plat.isAdl && (!validateArr8(in.eRatios) || !validateArr8(in.eCounts)))) {
                res.error = -EINVAL;
                return res;
            }
        }
        auto parseArr8 = [](const std::array<std::string, 8> &src) -> std::array<std::uint8_t, 8> {
            std::array<std::uint8_t, 8> out{};
            for (std::size_t i = 0; i < 8u; ++i) {
                out[i] = static_cast<std::uint8_t>(boardQtEditNumber(src[i], false) & 0xff);
            }
            return out;
        };
        const auto a = parseArr8(in.pRatios);
        const int cpuRc = r8RequireIntelCpu(bus);
        if (cpuRc != 0) { res.error = cpuRc; return res; }
        int rc = pack8BytesMsrWrite(bus, 0x1adu, a);
        if (rc != 0) { res.error = rc; return res; }
        std::uint32_t curMaxEax = 0, curMaxEdx = 0;
        rc = ocmbTransact(bus, 0u, 0u, 0x80000010u, false, plat.maxOcmbPolls, curMaxEax, curMaxEdx);
        if (rc != 0) { res.error = rc; return res; }
        if ((curMaxEax & 0xffu) < a[0]) {
            rc = wr150MaxRatio(bus, 0u, a[0], plat.maxOcmbPolls);
            if (rc != 0) { res.error = rc; return res; }
        }
        if (plat.isAdl || plat.physCores > 8u) {
            rc = pack8BytesMsrWrite(bus, 0x1aeu, parseArr8(in.pCounts));
            if (rc != 0) { res.error = rc; return res; }
        }
        if (plat.hwpEn && !plat.isAdl) {
            rc = wrHwpMinOrMax(bus, plat.logicalCores, a[0], true);
        } else {
            rc = wr199AllCpus(bus, plat.logicalCores, a[0]);
        }
        if (rc != 0) { res.error = rc; return res; }
        if (plat.isAdl) {
            rc = pack8BytesMsrWrite(bus, 0x650u, parseArr8(in.eRatios));
            if (rc != 0) { res.error = rc; return res; }
            rc = pack8BytesMsrWrite(bus, 0x651u, parseArr8(in.eCounts));
            if (rc != 0) { res.error = rc; return res; }
            rc = patchAdlAvx(bus, plat.cachedAvxOffset);
            if (rc != 0) { res.error = rc; return res; }
        }
        res.opsLog.push_back("apply_ratios_1ad0=" + std::to_string(a[0]));
        res.dialogShown = true;
        res.dialogTitle = "Write";
        res.dialogBody = "Applied!";
        res.refreshCalled = true;
        return res;
    }

    case Z790IntelCtlButton::PushButton3: { // Maxout All Limits (exact 13-step sequence)
        const int cpuRc = r8RequireIntelCpu(bus);
        if (cpuRc != 0) { res.error = cpuRc; return res; }
        // Step 1
        int rc = plat.hwpEn ? wrHwpMinOrMax(bus, plat.logicalCores, 0x78u, true)
                            : wr199AllCpus(bus, plat.logicalCores, 0x78u);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step1_hwp_or_199");

        // Step 2: Wr_150maxratio(Rd1AD()[0])
        std::uint64_t msr1ad = 0;
        rc = bus.msrRead(0u, 0x1adu, msr1ad);
        if (rc != 0) { res.error = rc; return res; }
        rc = wr150MaxRatio(bus, 0u, static_cast<std::uint32_t>(msr1ad & 0xffu), plat.maxOcmbPolls);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step2_maxratio");

        // Step 3: Wr_150max_ring_ratio(0x53)
        rc = wr150MaxDomainRatio(bus, 0x210u, 0x211u, 0x53u, plat.maxOcmbPolls);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step3_ring_83");

        // Step 4: iccmax() -> OCMB 0x16/0x17 |= 0x800003ff AND MSR 0x601 <- 0x1fff
        std::uint32_t iccEax = 0, iccEdx = 0;
        rc = ocmbTransact(bus, 0u, 0u, 0x80000016u, true, plat.maxOcmbPolls, iccEax, iccEdx);
        if (rc != 0) { res.error = rc; return res; }
        rc = ocmbWriteNoRead(bus, 0u, iccEax | 0x800003ffu, 0x80000017u);
        if (rc != 0) { res.error = rc; return res; }
        rc = bus.msrWrite(0u, 0x601u, UINT64_C(0x1fff));
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step4_iccmax");

        // Step 5: Wr_VR_CURRENT_CONFIG() -> RMW MSR 0x601[13:0] <- 0x1fff
        std::uint64_t msr601 = 0;
        rc = bus.msrRead(0u, 0x601u, msr601);
        if (rc != 0) { res.error = rc; return res; }
        msr601 = (msr601 & ~UINT64_C(0x3fff)) | UINT64_C(0x1fff);
        rc = bus.msrWrite(0u, 0x601u, msr601);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step5_vr_current");

        // Step 6: powerlimit() -> MSR 0x610 <- 0x00fe7fff00fe7fff
        rc = bus.msrWrite(0u, 0x610u, UINT64_C(0x00fe7fff00fe7fff));
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step6_powerlimit");

        // Step 7: wrratio_masked(..., 0x78) for every core
        for (unsigned c = 0; c < plat.physCores; ++c) {
            rc = wrRatioMaskedCore(bus, c, 0x78u, plat.maxOcmbPolls);
            if (rc != 0) { res.error = rc; return res; }
        }
        res.opsLog.push_back("step7_all_cores_120");

        // Step 8: set_avxoffset_390(0) -> OCMB 0x8000001b <- 0
        rc = ocmbWriteNoRead(bus, 0u, 0u, 0x8000001bu);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step8_avx_0");

        // Step 9: disable_ringdownbin(true) -> OCMB 0x18/0x19 bit 1
        rc = ocmbRmwBit(bus, 0u, 0x18u, 0x19u, 0x02u, true, true, plat.maxOcmbPolls);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step9_dis_ring_downbin");

        // Step 10: set_tvb_clip(false) -> OCMB 0x18/0x19 bit 2
        rc = ocmbRmwBit(bus, 0u, 0x18u, 0x19u, 0x04u, true, false, plat.maxOcmbPolls);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step10_dis_tvb_clip");

        // Step 11: disable_volt_opt(true) -> OCMB 0x18/0x19 bit 3
        rc = ocmbRmwBit(bus, 0u, 0x18u, 0x19u, 0x08u, true, false, plat.maxOcmbPolls);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step11_dis_volt_opt");

        // Step 12: disable_vmax(true) -> OCMB 0x18/0x19 bit 4
        rc = ocmbRmwBit(bus, 0u, 0x18u, 0x19u, 0x10u, true, false, plat.maxOcmbPolls);
        if (rc != 0) { res.error = rc; return res; }
        res.opsLog.push_back("step12_dis_vmax");

        // Step 13: if (is_adl) patch_adl_avx()
        if (plat.isAdl) {
            rc = patchAdlAvx(bus, plat.cachedAvxOffset);
            if (rc != 0) { res.error = rc; return res; }
            res.opsLog.push_back("step13_patch_adl_avx");
        }

        res.dialogShown = true;
        res.dialogTitle = "Write";
        res.dialogBody = "Applied!";
        res.refreshCalled = true;
        return res;
    }

    case Z790IntelCtlButton::PushButton4: { // Write (29-way domain_2)
        res.domain2Result = executeZ790IntelCtlDomain2(bus, plat, in.domain2Req, mode);
        res.error = res.domain2Result.error;
        res.dialogShown = res.domain2Result.dialogShown;
        res.dialogTitle = res.domain2Result.dialogTitle;
        res.dialogBody = res.domain2Result.dialogBody;
        res.refreshCalled = false;
        res.opsLog = res.domain2Result.opsLog;
        return res;
    }

    case Z790IntelCtlButton::PushButton5: { // Apply Core
        if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
            std::uint32_t u = 0;
            if (!in.pCoreTargetText.empty() &&
                (!parseStrictUInt32(in.pCoreTargetText, u) || u > 255u)) {
                res.error = -EINVAL;
                return res;
            }
            if (plat.isAdl && !in.eCoreTargetText.empty() &&
                (!parseStrictUInt32(in.eCoreTargetText, u) || u > 255u)) {
                res.error = -EINVAL;
                return res;
            }
        }
        const int cpuRc = r8RequireIntelCpu(bus);
        if (cpuRc != 0) { res.error = cpuRc; return res; }
        int rc = 0;
        if (!in.pCoreTargetText.empty()) {
            const auto v = static_cast<std::uint32_t>(boardQtEditNumber(in.pCoreTargetText, false));
            rc = wr150MaxRatio(bus, 0u, v, plat.maxOcmbPolls);
            if (rc != 0) { res.error = rc; return res; }
            std::array<std::uint8_t, 8> arr;
            arr.fill(static_cast<std::uint8_t>(v & 0xffu));
            rc = pack8BytesMsrWrite(bus, 0x1adu, arr);
            if (rc != 0) { res.error = rc; return res; }
            rc = (plat.hwpEn && !plat.isAdl) ? wrHwpMinOrMax(bus, plat.logicalCores, v, true)
                                             : wr199AllCpus(bus, plat.logicalCores, v);
            if (rc != 0) { res.error = rc; return res; }
            const unsigned pLim = plat.isAdl ? plat.pCores : plat.physCores;
            for (unsigned c = 0; c < pLim; ++c) {
                rc = wrRatioMaskedCore(bus, c, v, plat.maxOcmbPolls);
                if (rc != 0) { res.error = rc; return res; }
            }
            res.opsLog.push_back("apply_core_p=" + std::to_string(v));
        }
        if (plat.isAdl && !in.eCoreTargetText.empty()) {
            const auto v = static_cast<std::uint32_t>(boardQtEditNumber(in.eCoreTargetText, false));
            if (!plat.hwpEn) {
                rc = wr199AllCpus(bus, plat.logicalCores, v);
                if (rc != 0) { res.error = rc; return res; }
            }
            std::array<std::uint8_t, 8> arr;
            arr.fill(static_cast<std::uint8_t>(v & 0xffu));
            rc = pack8BytesMsrWrite(bus, 0x650u, arr);
            if (rc != 0) { res.error = rc; return res; }
            for (unsigned c = plat.pCores; c < plat.physCores; ++c) {
                rc = wrRatioMaskedCore(bus, c, v, plat.maxOcmbPolls);
                if (rc != 0) { res.error = rc; return res; }
            }
            res.opsLog.push_back("apply_core_e=" + std::to_string(v));
        }
        if (plat.isAdl) {
            rc = patchAdlAvx(bus, plat.cachedAvxOffset);
            if (rc != 0) { res.error = rc; return res; }
        }
        res.dialogShown = true;
        res.dialogTitle = "Write";
        res.dialogBody = "Applied!";
        res.refreshCalled = true;
        return res;
    }

    case Z790IntelCtlButton::PushButton6: { // Apply Ring
        if (in.ringTargetText.empty()) {
            res.error = -EINVAL;
            res.dialogShown = true;
            res.dialogTitle = "Error";
            res.dialogBody = "Nothing to Write!";
            return res;
        }
        std::uint32_t v = 0;
        if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
            if (!parseStrictUInt32(in.ringTargetText, v) || v > 255u) {
                res.error = -EINVAL;
                return res;
            }
        } else {
            v = static_cast<std::uint32_t>(boardQtEditNumber(in.ringTargetText, false));
        }

        const int cpuRc = r8RequireIntelCpu(bus);
        if (cpuRc != 0) { res.error = cpuRc; return res; }

        // MAXIMUS + RKL temporary VCore safety bump when EC::Rd_ECRAM(0, 0xe7) indicates manual mode.
        bool manualMode = false;
        const std::uint32_t origVcore = plat.currentVcoreMv;
        if (plat.isMaximus && plat.isRkl && ec) {
            std::uint8_t ecE7 = 0;
            if (ec->readEcRamByte(0u, 0xe7u, ecE7) == 0 && (ecE7 & 1u) != 0u) {
                manualMode = true;
                if (origVcore >= 1251u && origVcore <= 1649u) {
                    res.ringVcoreBumped = true;
                    res.ringBumpTargetMv = 1750u;
                    plat.currentVcoreMv = 1750u;
                    res.opsLog.push_back("ring_vcore_bump=1750");
                } else if (origVcore >= 1650u && origVcore <= 1849u) {
                    res.ringVcoreBumped = true;
                    res.ringBumpTargetMv = 1850u;
                    plat.currentVcoreMv = 1850u;
                    res.opsLog.push_back("ring_vcore_bump=1850");
                }
            }
        }

        // Wr_Ratio_cache(v): OCMB 0x210/0x211 + usleep(1000) + MSR 0x620[15:0] = (v<<8)|v
        int rc = wr150MaxDomainRatio(bus, 0x210u, 0x211u, v, plat.maxOcmbPolls);
        if (rc != 0) { res.error = rc; return res; }
        rc = bus.clock().delayUs(1000u);
        if (rc != 0) { res.error = rc; return res; }
        std::uint64_t msr620 = 0;
        rc = bus.msrRead(0u, 0x620u, msr620);
        if (rc != 0) { res.error = rc; return res; }
        const std::uint64_t ringPair = (static_cast<std::uint64_t>(v & 0xffu) << 8) | (v & 0xffu);
        msr620 = (msr620 & ~UINT64_C(0xffff)) | ringPair;
        rc = bus.msrWrite(0u, 0x620u, msr620);
        if (rc != 0) { res.error = rc; return res; }
        if (plat.isArlOrNvl) {
            rc = bus.msrWrite(0u, 0x620u, msr620);
            if (rc != 0) { res.error = rc; return res; }
        }
        res.opsLog.push_back("ring_cache_msr620=" + std::to_string(v & 0xffu));

        // Restore original VCore if bumped and still manual mode.
        if (manualMode && origVcore > 1250u && ec) {
            std::uint8_t ecE7 = 0;
            if (ec->readEcRamByte(0u, 0xe7u, ecE7) == 0 && (ecE7 & 1u) != 0u) {
                plat.currentVcoreMv = origVcore;
                res.ringVcoreRestored = true;
                res.opsLog.push_back("ring_vcore_restored=" + std::to_string(origVcore));
            }
        }

        res.dialogShown = true;
        res.dialogTitle = "Write";
        res.dialogBody = "Applied!";
        res.refreshCalled = false;
        return res;
    }

    case Z790IntelCtlButton::PushButton7: { // Apply BCLK
        double targetBclk = 0.0;
        double targetPcie = 0.0;
        bool pcieParseOk = true;
        if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
            if (!parseStrictDouble(in.bclkText, targetBclk)) {
                res.error = -EINVAL;
                return res;
            }
            pcieParseOk = parseStrictDouble(in.pcieText, targetPcie);
        } else {
            targetBclk = boardQtToDouble(in.bclkText);
            targetPcie = boardQtToDouble(in.pcieText);
        }
        const int cpuRc = r8RequireIntelCpu(bus);
        if (cpuRc != 0) { res.error = cpuRc; return res; }
        res.error = applyBclkTarget(bus, ec, smbus, plat, targetBclk, targetPcie, pcieParseOk, mode,
                                    res.bclkUsedInternalOcmb, res.bclkUsedExternalCg0xd2,
                                    res.bclkFd0RampSteps, res.bclkFd1RampSteps, res.opsLog);
        if (res.error == 0) {
            res.dialogShown = false; // Apply BCLK shows NO QMessageBox!
            res.refreshCalled = true;
        }
        return res;
    }

    case Z790IntelCtlButton::PushButton8: { // Apply (Per-Core Matrix)
        const std::size_t n = std::min<std::size_t>(plat.physCores, in.perCoreRows.size());
        if (mode == R8IntelExecutionMode::SafeHardwareWrite) {
            for (std::size_t i = 0; i < n; ++i) {
                const auto &row = in.perCoreRows[i];
                std::uint32_t tmpU = 0;
                std::int32_t tmpI = 0;
                if (!row.ratioText.empty() && !parseStrictUInt32(row.ratioText, tmpU)) {
                    res.error = -EINVAL;
                    return res;
                }
                if (!row.voltageMvText.empty() && !parseStrictUInt32(row.voltageMvText, tmpU)) {
                    res.error = -EINVAL;
                    return res;
                }
                if (!row.offsetMvText.empty() && !parseStrictInt32(row.offsetMvText, tmpI)) {
                    res.error = -EINVAL;
                    return res;
                }
            }
        }
        const int cpuRc = r8RequireIntelCpu(bus);
        if (cpuRc != 0) { res.error = cpuRc; return res; }
        int rc = ocmbRmwBit(bus, 0u, 0x14u, 0x15u, 0x08u, true, false, plat.maxOcmbPolls);
        if (rc != 0) { res.error = rc; return res; }

        std::uint8_t maxP = 0, maxE = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const auto &row = in.perCoreRows[i];
            const auto ratio = static_cast<std::uint32_t>(boardQtEditNumber(row.ratioText, false));
            const auto mv = static_cast<std::uint32_t>(boardQtEditNumber(row.voltageMvText, false));
            const auto off = static_cast<std::int32_t>(boardQtEditNumber(row.offsetMvText, true));
            if (i < plat.overrideChecked.size()) plat.overrideChecked[i] = row.overrideChecked;

            const bool is7Arg = (i == 0u || i == 1u);
            const bool is6ArgP = (i >= 2u && i < plat.pCores);
            const bool is6ArgEHead = (i >= plat.pCores && ((i - plat.pCores) % 4u == 0u) &&
                                      ((i - plat.pCores) / 4u <= 4u));
            if (is7Arg || is6ArgP || is6ArgEHead) {
                rc = writePerCoreVoltageTargetRatio(
                    bus, static_cast<unsigned>(i), mv, row.overrideChecked, off, ratio,
                    is7Arg, plat.isArlOrNvl, plat.maxOcmbPolls, res.opsLog);
                if (rc != 0) { res.error = rc; return res; }
            }
            if (!row.ratioText.empty()) {
                rc = wrRatioMaskedCore(bus, static_cast<unsigned>(i), ratio, plat.maxOcmbPolls);
                if (rc != 0) { res.error = rc; return res; }
                const auto r8 = static_cast<std::uint8_t>(ratio & 0xffu);
                if (i < plat.pCores) { if (r8 > maxP) maxP = r8; }
                else { if (r8 > maxE) maxE = r8; }
            }
        }

        if (!plat.syncLockChecked) {
            std::array<std::uint8_t, 8> pArr;
            pArr.fill(maxP);
            rc = pack8BytesMsrWrite(bus, 0x1adu, pArr);
            if (rc != 0) { res.error = rc; return res; }
            if (plat.isAdl) {
                std::array<std::uint8_t, 8> eArr;
                eArr.fill(maxE);
                rc = pack8BytesMsrWrite(bus, 0x650u, eArr);
                if (rc != 0) { res.error = rc; return res; }
            }
        }

        if (plat.isAdl) {
            for (std::size_t i = 0; i < n; ++i) {
                std::uint64_t msr198 = 0;
                rc = bus.msrRead(static_cast<unsigned>(i), 0x198u, msr198);
                if (rc != 0) { res.error = rc; return res; }
            }
            rc = patchAdlAvx(bus, plat.cachedAvxOffset);
            if (rc != 0) { res.error = rc; return res; }
        } else {
            for (std::size_t i = 0; i < n; ++i) {
                const auto ratio = static_cast<std::uint32_t>(boardQtEditNumber(in.perCoreRows[i].ratioText, false));
                rc = wr150MaxRatio(bus, static_cast<unsigned>(i), ratio, plat.maxOcmbPolls);
                if (rc != 0) { res.error = rc; return res; }
            }
        }

        res.dialogShown = true;
        res.dialogTitle = "Write";
        res.dialogBody = "Applied!";
        res.refreshCalled = true;
        return res;
    }

    case Z790IntelCtlButton::PushButton9: { // XOC
        res.spawnedWindow = "adl_xoc";
        res.quitOnCloseFlag = true;   // Qt::WA_QuitOnClose (0x4c)
        res.deleteOnCloseFlag = true; // Qt::WA_DeleteOnClose (0x37)
        res.dialogShown = false;
        res.refreshCalled = false;
        return res;
    }

    case Z790IntelCtlButton::PushButton10: { // Toggle Dynamic Mem
        const int cpuRc = r8RequireIntelCpu(bus);
        if (cpuRc != 0) { res.error = cpuRc; return res; }
        const std::uint32_t nextVal = plat.dynMemToggle ? 4u : 1u;
        std::uint64_t mchbar = 0;
        int rc = resolveHostBridgeMchbar(bus, plat.isArlOrNvl, mode, mchbar);
        if (rc != 0) { res.error = rc; return res; }
        rc = r8MmioWrite(bus, mchbar, 0x5da0u, 4, nextVal);
        if (rc != 0) { res.error = rc; return res; }
        rc = r8MmioWrite(bus, mchbar, 0x5da4u, 4, 0x80000122u);
        if (rc != 0) { res.error = rc; return res; }
        plat.dynMemToggle = !plat.dynMemToggle;
        res.dynMemWrittenVal = nextVal;
        res.opsLog.push_back("set_dynamic_freq=" + std::to_string(nextVal));
        res.dialogShown = false;
        res.refreshCalled = false;
        return res;
    }

    case Z790IntelCtlButton::PushButton11: { // Save Profile (16-row profile.pro)
        if (in.simulateSaveOpenFailure) {
            res.error = -EIO;
            res.dialogShown = true;
            res.dialogTitle = "..";
            res.dialogBody = "File not saved";
            return res;
        }
        res.savedProfileCsv = serializeZ790IntelCtlProfileCsv(in.profileToSave);
        res.dialogShown = false;
        res.refreshCalled = false;
        return res;
    }

    case Z790IntelCtlButton::PushButton12: { // Load Profile (16-row profile.pro)
        res.loadProfileResult = executeZ790IntelCtlLoadProfile(bus, ec, smbus, plat,
                                                               in.profileCsvToLoad, mode);
        res.error = res.loadProfileResult.error;
        res.dialogShown = res.loadProfileResult.dialogShown;
        res.dialogTitle = res.loadProfileResult.dialogTitle;
        res.dialogBody = res.loadProfileResult.dialogBody;
        res.refreshCalled = res.loadProfileResult.refreshCalled;
        res.opsLog = res.loadProfileResult.opsLog;
        return res;
    }

    case Z790IntelCtlButton::PushButton13: { // Synch All Overrides (pure UI, 0 HW writes)
        const std::size_t n = std::min<std::size_t>(plat.physCores, plat.overrideChecked.size());
        for (std::size_t i = 0; i < n; ++i) plat.overrideChecked[i] = true;
        res.dialogShown = false;
        res.refreshCalled = false;
        res.opsLog.push_back("synch_overrides_count=" + std::to_string(n));
        return res;
    }

    case Z790IntelCtlButton::PushButton14: { // Loop Boost Curve
        const int cpuRc = r8RequireIntelCpu(bus);
        if (cpuRc != 0) { res.error = cpuRc; return res; }
        for (unsigned n = 1u; n <= plat.logicalCores && plat.boostLoopRunning; ++n) {
            const std::uint64_t loops = UINT64_C(50000000000) / static_cast<std::uint64_t>(n);
            const unsigned ticks = (4500u / n) + (n * 70u);
            res.boostLoopLabels.push_back(std::to_string(n) + " threads");
            res.boostLoopPrimerCounts.push_back(loops);
            res.opsLog.push_back("boost_n=" + std::to_string(n) + " ticks=" + std::to_string(ticks));
            const int rc = bus.clock().delayUs(200u);
            if (rc != 0) {
                res.error = rc;
                return res;
            }
            if (in.stopLoopAfterThreads != 0u && n >= in.stopLoopAfterThreads) {
                plat.boostLoopRunning = false;
                break;
            }
        }
        res.dialogShown = false;
        res.refreshCalled = false;
        return res;
    }
    }

    res.error = -EINVAL;
    return res;
}

} }
