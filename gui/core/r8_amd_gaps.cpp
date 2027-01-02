// SPDX-License-Identifier: GPL-2.0-only
#include "r8_amd_gaps.h"

#include "board_panel.h"
#include "board_qt_integer.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include "r4_x870e_a.h"
#include "r5_trx50_a.h"
#include "r7_x870e_c.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <utility>

namespace octool { namespace core {

namespace {

using capture_json::Json;
using capture_json::check;

// ---------------------------------------------------------------------------
// Formatting & Strict Parsing Helpers (Zero Qt / Zero OS Headers)
// ---------------------------------------------------------------------------
std::string hexU32(std::uint32_t value, unsigned width = 8) {
    static const char digits[] = "0123456789abcdef";
    std::string out(width + 2u, '0');
    out[1] = 'x';
    for (unsigned i = 0; i < width; ++i) {
        out[width + 1u - i] = digits[value & 0xfu];
        value >>= 4;
    }
    return out;
}

std::string jsonQuote(const std::string &s) {
    static const char digits[] = "0123456789abcdef";
    std::string out = "\"";
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c < 0x20u) {
            out += "\\u00";
            out += digits[c >> 4];
            out += digits[c & 0xfu];
        } else {
            out += static_cast<char>(c);
        }
    }
    out += '"';
    return out;
}

std::string jsonNumber(double value) {
    if (!std::isfinite(value)) return "null";
    std::ostringstream s;
    s.imbue(std::locale::classic());
    s << std::setprecision(17) << value;
    return s.str();
}

std::uint32_t readLe32(const std::vector<std::uint8_t> &bytes, std::size_t offset) {
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
}

int decodeBinary32(std::uint32_t raw, double &outValue) {
    outValue = 0.0;
    // Classify quiet/signalling NaN and +/-Inf before touching the FPU.
    if ((raw & 0x7f800000u) == 0x7f800000u) return -EDOM;
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559,
                  "Granite Ridge PM decoding requires IEEE-754 binary32");
    float f = 0.0f;
    std::memcpy(&f, &raw, sizeof(f));
    outValue = static_cast<double>(f);
    return 0;
}

std::string trimAscii(const std::string &text) {
    std::size_t start = 0;
    while (start < text.size() &&
           (text[start] == ' ' || text[start] == '\t' || text[start] == '\r' || text[start] == '\n')) {
        ++start;
    }
    std::size_t end = text.size();
    while (end > start &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' || text[end - 1] == '\n')) {
        --end;
    }
    return text.substr(start, end - start);
}

bool parseStrictUInt32(const std::string &text, std::uint32_t &out) {
    out = 0;
    const std::string s = trimAscii(text);
    if (s.empty()) return false;
    std::size_t pos = 0;
    if (s[pos] == '+') ++pos;
    if (pos >= s.size()) return false;
    std::uint64_t val = 0;
    for (; pos < s.size(); ++pos) {
        if (s[pos] < '0' || s[pos] > '9') return false;
        val = val * 10u + static_cast<unsigned>(s[pos] - '0');
        if (val > UINT32_MAX) return false;
    }
    out = static_cast<std::uint32_t>(val);
    return true;
}

bool parseStrictInt32(const std::string &text, std::int32_t &out) {
    out = 0;
    const std::string s = trimAscii(text);
    if (s.empty()) return false;
    std::size_t pos = 0;
    bool neg = false;
    if (s[pos] == '+') ++pos;
    else if (s[pos] == '-') { neg = true; ++pos; }
    if (pos >= s.size()) return false;
    const std::uint64_t limit = neg ? UINT64_C(2147483648) : UINT64_C(2147483647);
    std::uint64_t val = 0;
    for (; pos < s.size(); ++pos) {
        if (s[pos] < '0' || s[pos] > '9') return false;
        val = val * 10u + static_cast<unsigned>(s[pos] - '0');
        if (val > limit) return false;
    }
    if (neg) {
        if (val == UINT64_C(2147483648)) out = std::numeric_limits<std::int32_t>::min();
        else out = -static_cast<std::int32_t>(val);
    } else {
        out = static_cast<std::int32_t>(val);
    }
    return true;
}

bool parseStrictDouble(const std::string &text, double &out) {
    out = 0.0;
    const std::string s = trimAscii(text);
    if (s.empty()) return false;
    if (s.find_first_not_of("0123456789+-.eE") != std::string::npos) return false;
    std::istringstream in(s);
    in.imbue(std::locale::classic());
    double v = 0.0;
    in >> v;
    if (in.fail() || in.rdbuf()->sgetc() != std::char_traits<char>::eof()) return false;
    if (!std::isfinite(v)) return false;
    out = v;
    return true;
}

// Reproduces QString::toUInt(&ok, 16) including Qt whitespace, optional '+'
// and optional "0x"/"0X" prefix.
std::uint32_t parseQtHexUInt32(const std::string &text, bool &okOut) {
    okOut = false;
    std::size_t pos = skipBoardQtSpace(text, 0);
    if (pos < text.size() && text[pos] == '+') ++pos;
    if (pos + 1 < text.size() && text[pos] == '0' &&
        (text[pos + 1] == 'x' || text[pos + 1] == 'X')) {
        pos += 2;
    }
    const std::size_t firstDigit = pos;
    std::uint64_t value = 0;
    while (pos < text.size()) {
        const unsigned d = capture_json::hexDigit(text[pos]);
        if (d >= 16u) break;
        value = (value << 4) | d;
        if (value > UINT32_MAX) return 0;
        ++pos;
    }
    if (pos == firstDigit || skipBoardQtSpace(text, pos) != text.size()) return 0;
    okOut = true;
    return static_cast<std::uint32_t>(value);
}

bool parseStrictHexByte(const std::string &text, std::uint8_t &byteOut,
                        std::uint32_t &u32Out, bool &okOut) {
    byteOut = 0;
    u32Out = parseQtHexUInt32(text, okOut);
    if (!okOut || u32Out > 0xffu) return false;
    byteOut = static_cast<std::uint8_t>(u32Out);
    return true;
}

bool parseStrictLoadlineLevel(const std::string &text, unsigned &levelOut) {
    levelOut = 1;
    std::uint32_t u = 0;
    if (!parseStrictUInt32(text, u) || u < 1u || u > 8u) return false;
    levelOut = static_cast<unsigned>(u);
    return true;
}

std::string lookupEdit(const std::map<std::string, std::string> &edits, const char *key) {
    const std::map<std::string, std::string>::const_iterator it = edits.find(key);
    return it == edits.end() ? std::string() : it->second;
}

std::int32_t truncateDoubleToInt32(double value) {
    const double t = std::trunc(value);
    if (!(t >= -2147483648.0 && t < 2147483648.0))
        return std::numeric_limits<std::int32_t>::min();
    return static_cast<std::int32_t>(t);
}

// Encodes sign-magnitude SMBus rail byte for 1.8VPLL (base=1800, step=10)
// and C1V0 (base=1000, step=5).
int encodeTr5SignMagRail(std::uint32_t mv, std::uint32_t base, std::uint32_t step,
                         R8AmdExecMode mode, std::uint8_t &outByte) {
    outByte = 0;
    const std::int32_t signedMv = static_cast<std::int32_t>(mv);
    if (mode == R8AmdExecMode::SafeHardwareWrite) {
        if (mv > base + 127u * step) return -EINVAL;
        if (mv >= base) {
            outByte = static_cast<std::uint8_t>((mv - base) / step);
        } else {
            const std::uint32_t delta = (base - mv) / step;
            if (delta > 127u) return -EINVAL;
            outByte = static_cast<std::uint8_t>(delta | 0x80u);
        }
        return 0;
    }
    // FaithfulElfReplay: compares as signed int32 (> base - 1), then divides unsigned.
    if (signedMv > static_cast<std::int32_t>(base - 1u)) {
        outByte = static_cast<std::uint8_t>(((mv - base) / step) & 0xffu);
    } else {
        outByte = static_cast<std::uint8_t>((((base - mv) / step) | 0x80u) & 0xffu);
    }
    return 0;
}

// Bank 2 Enable RMW shared by tr5_mb2::on_pushButton_clicked and
// tr5_mb::on_pushButton_clicked.
int executeTr5Bank2Enable(R8EcTransport &ec, bool checked, R8AmdExecMode mode,
                          std::uint8_t &r5cAfter, std::uint8_t &r5dAfter) {
    std::uint8_t r5c = 0, r58 = 0, r5d = 0, r59 = 0;
    int rc = ec.readEcRamByte(2, 0x5c, r5c);
    if (rc != 0 && mode == R8AmdExecMode::SafeHardwareWrite) return rc;
    rc = ec.readEcRamByte(2, 0x58, r58);
    if (rc != 0 && mode == R8AmdExecMode::SafeHardwareWrite) return rc;
    rc = ec.readEcRamByte(2, 0x5d, r5d);
    if (rc != 0 && mode == R8AmdExecMode::SafeHardwareWrite) return rc;
    rc = ec.readEcRamByte(2, 0x59, r59);
    if (rc != 0 && mode == R8AmdExecMode::SafeHardwareWrite) return rc;
    (void)r58;
    (void)r59;

    if (checked) {
        r5cAfter = static_cast<std::uint8_t>(r5c & 0xfdu);
        r5dAfter = static_cast<std::uint8_t>(r5d | 0x08u);
        rc = ec.writeEcRamByte(2, 0x58, 0x02);
        if (rc != 0 && mode == R8AmdExecMode::SafeHardwareWrite) return rc;
        rc = ec.writeEcRamByte(2, 0x5c, r5cAfter);
        if (rc != 0 && mode == R8AmdExecMode::SafeHardwareWrite) return rc;
        rc = ec.writeEcRamByte(2, 0x59, 0x08);
        if (rc != 0 && mode == R8AmdExecMode::SafeHardwareWrite) return rc;
        rc = ec.writeEcRamByte(2, 0x5d, r5dAfter);
        if (rc != 0 && mode == R8AmdExecMode::SafeHardwareWrite) return rc;
    } else {
        r5cAfter = r5c;
        r5dAfter = static_cast<std::uint8_t>(r5d & 0xf7u);
        rc = ec.writeEcRamByte(2, 0x59, 0x08);
        if (rc != 0 && mode == R8AmdExecMode::SafeHardwareWrite) return rc;
        rc = ec.writeEcRamByte(2, 0x5d, r5dAfter);
        if (rc != 0 && mode == R8AmdExecMode::SafeHardwareWrite) return rc;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Offline In-Memory Mock Bus for board_panel_registry.h Capture Decoders
// ---------------------------------------------------------------------------
class CaptureClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override { now_ += us; return 0; }
private:
    std::uint64_t now_ = 0;
};

struct CaptureEcOp {
    bool write;
    std::uint8_t bank, offset, value;
};

class CaptureEc final : public R8EcTransport {
public:
    int failAfter = -1;
    int failCode = -ETIMEDOUT;
    bool failStartEc = false;
    std::map<std::uint16_t, std::uint8_t> ram;
    std::vector<CaptureEcOp> ops;

    void seed(std::uint8_t bank, std::uint8_t off, std::uint8_t val) {
        ram[static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8) | off)] = val;
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        out = 0;
        if (failAfter >= 0 && static_cast<int>(ops.size()) >= failAfter) return failCode;
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8) | offset);
        if (bank == 0 && offset == 0x01) {
            const std::map<std::uint16_t, std::uint8_t>::const_iterator it = ram.find(key);
            out = (it != ram.end()) ? it->second : 0x80u;
        } else {
            const std::map<std::uint16_t, std::uint8_t>::const_iterator it = ram.find(key);
            out = (it != ram.end()) ? it->second : 0u;
        }
        ops.push_back({false, bank, offset, out});
        return 0;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        if (failAfter >= 0 && static_cast<int>(ops.size()) >= failAfter) return failCode;
        const std::uint16_t key = static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8) | offset);
        ram[key] = value;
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

    int stopEc() override { return writeEcRamByte(4, 0x00, 0x00); }
    int startEc() override {
        if (failStartEc) return -ETIMEDOUT;
        return writeEcRamByte(4, 0x00, 0x02);
    }

    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *buf, std::size_t len) override {
        if (!buf || len == 0 || len > 32) return -EINVAL;
        std::memset(buf, 0, len);
        return 0;
    }

    int writeEcI2c(std::uint8_t addr, std::uint8_t reg, const std::uint8_t *buf, std::size_t len) override {
        if (!buf || len == 0 || len > 32) return -EINVAL;
        int rc = writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = writeEcRamByte(0, 0x24, static_cast<std::uint8_t>(len));
        if (rc != 0) return rc;
        for (std::size_t i = 0; i < len; ++i) {
            rc = writeEcRamByte(0, static_cast<std::uint8_t>(4u + i), buf[i]);
            if (rc != 0) return rc;
        }
        rc = writeEcRamByte(0, 0x00, 0x30);
        if (rc != 0) return rc;
        return writeEcRamByte(0, 0x24, 0x00);
    }
};

class CaptureSmb final : public R8SmbusI2cTransport {
public:
    struct Entry { bool word; std::uint8_t addr, cmd; std::uint16_t val; };
    std::vector<Entry> writes;
    int failCode = 0;

    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *diag) override {
        if (diag) { diag->error = 0; diag->polls = 1; diag->rawStatus = 0; }
        return R8BusProbeStatus::Hit;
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

class CaptureBus final : public R8LowLevelBus {
public:
    CaptureClock clk;
    std::map<std::uint64_t, std::uint64_t> mem;
    std::map<std::uint32_t, std::uint32_t> smn;
    std::uint32_t lastSmnIndex = 0;

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        const std::map<std::uint64_t, std::uint64_t>::const_iterator it = mem.find(phys);
        out = (it != mem.end()) ? it->second : 0u;
        return 0;
    }
    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        mem[phys] = value;
        return 0;
    }
    int pciRead(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, int, std::uint32_t &out) override {
        out = 0;
        if (bus == 0 && dev == 0 && fn == 0 && off == 0xfc) {
            const std::map<std::uint32_t, std::uint32_t>::const_iterator it = smn.find(lastSmnIndex);
            if (it != smn.end()) out = it->second;
        }
        return 0;
    }
    int pciWrite(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, int, std::uint32_t value) override {
        if (bus == 0 && dev == 0 && fn == 0) {
            if (off == 0xf8) lastSmnIndex = value;
            else if (off == 0xfc) smn[lastSmnIndex] = value;
        }
        return 0;
    }
    int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { out = 0; return 0; }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return 0; }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { return CpuIdReply(); }
    R8Clock &clock() override { return clk; }
};

R8AmdExecMode parseModeField(const Json &inputs) {
    if (!inputs.has("mode")) return R8AmdExecMode::SafeHardwareWrite;
    const Json &m = inputs.at("mode");
    check(m.kind == Json::String, "Expected string execution mode");
    if (m.text == "safe") return R8AmdExecMode::SafeHardwareWrite;
    if (m.text == "replay") return R8AmdExecMode::FaithfulElfReplay;
    check(false, "Expected mode 'safe' or 'replay'");
    return R8AmdExecMode::SafeHardwareWrite;
}

bool parseBoolField(const Json &obj, const char *key, bool defaultValue = false) {
    if (!obj.has(key)) return defaultValue;
    const Json &v = obj.at(key);
    check(v.kind == Json::Boolean, "Expected Boolean field");
    return v.text == "true";
}

std::map<std::string, std::string> parseEditsObject(const Json &inputs,
                                                    const std::map<std::string, std::string> *overrides) {
    std::map<std::string, std::string> out;
    if (inputs.has("edits")) {
        const Json &e = inputs.at("edits");
        check(e.kind == Json::Object, "Expected edits object");
        for (std::map<std::string, Json>::const_iterator it = e.members.begin(); it != e.members.end(); ++it) {
            check(it->second.kind == Json::String, "Expected string edit value");
            out[it->first] = it->second.text;
        }
    }
    if (overrides) {
        for (std::map<std::string, std::string>::const_iterator it = overrides->begin();
             it != overrides->end(); ++it) {
            out[it->first] = it->second;
        }
    }
    return out;
}

std::vector<std::uint8_t> decodeHexBytes(const std::string &hex) {
    check((hex.size() & 1u) == 0u, "Hex byte payload must have even length");
    std::vector<std::uint8_t> out;
    out.reserve(hex.size() / 2u);
    for (std::size_t i = 0; i < hex.size(); i += 2u) {
        const unsigned hi = capture_json::hexDigit(hex[i]);
        const unsigned lo = capture_json::hexDigit(hex[i + 1u]);
        check(hi < 16u && lo < 16u, "Invalid hex digit in payload");
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return out;
}

// ---------------------------------------------------------------------------
// Granite Ridge Common-Word Metadata Table (301 Words Partition)
// ---------------------------------------------------------------------------
struct CommonMeta {
    GranitePmWordClass cls;
    const char *gapId;
    const char *gapGroup;
    const char *name;
    const char *unit;
    std::uint32_t smuAddr;
    const char *producerKind;
    const char *note;
};

CommonMeta classifyCommonWord(unsigned index) {
    // 1. 13 granite-common-r7-raw words (R7-B policy/subrecord/sample-maxima)
    switch (index) {
    case 2:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/2", "granite-common-r7-raw",
                "PPT scaled consumer limit", "unverified", 0x9e58u, "direct",
                "Direct consumer policy record; granite_pm_policy_direct_word_can_postdate_companion_samples."};
    case 3:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/3", "granite-common-r7-raw",
                "PPT consumer subrecord (sample mean)", "unverified", 0x9e64u, "sample_mean",
                "Sample mean of consumer subrecord +12 (acc 0x15324); physical unit unverified."};
    case 4:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/4", "granite-common-r7-raw",
                "Slow PPT scaled consumer limit", "unverified", 0x9e98u, "direct",
                "Slow PPT scaled consumer limit; postdate quirk applies."};
    case 5:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/5", "granite-common-r7-raw",
                "Slow PPT consumer subrecord (sample mean)", "unverified", 0x9ea4u, "sample_mean",
                "Slow PPT consumer subrecord mean (acc 0x15328); physical unit unverified."};
    case 6:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/6", "granite-common-r7-raw",
                "Slow PPT APU-only scaled consumer limit", "unverified", 0x9ed8u, "direct",
                "Slow PPT APU-only scaled consumer limit; postdate quirk applies."};
    case 7:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/7", "granite-common-r7-raw",
                "Slow PPT APU-only consumer subrecord (sample mean)", "unverified", 0x9ee4u, "sample_mean",
                "Slow PPT APU-only consumer subrecord mean (acc 0x1532c); physical unit unverified."};
    case 8:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/8", "granite-common-r7-raw",
                "TDC stored policy limit", "unverified", 0x9f20u, "direct",
                "TDC stored policy limit; postdate quirk applies."};
    case 9:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/9", "granite-common-r7-raw",
                "TDC consumer subrecord (sample mean)", "unverified", 0x9f2cu, "sample_mean",
                "TDC consumer subrecord mean (acc 0x15330); physical unit unverified."};
    case 10:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/10", "granite-common-r7-raw",
                "TjMax stored policy limit", "unverified", 0x9f84u, "direct",
                "TjMax stored policy limit; postdate quirk applies."};
    case 11:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/11", "granite-common-r7-raw",
                "TjMax consumer subrecord (sample mean)", "unverified", 0x9f90u, "sample_mean",
                "TjMax consumer subrecord mean (acc 0x15334); physical unit unverified."};
    case 63:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/63", "granite-common-r7-raw",
                "EDC stored policy limit", "unverified", 0xa13cu, "direct",
                "EDC stored policy limit (adjacent word 64 is SVI channel 0 max in A)."};
    case 270:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/270", "granite-common-r7-raw",
                "SMU 0xa3b4 sample maximum", "unverified", 0xa3b4u, "sample_maximum",
                "Sample maximum from zero (acc 0x15550); physical source and unit unverified."};
    case 272:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/272", "granite-common-r7-raw",
                "SMU 0xaedc sample maximum", "unverified", 0xaedcu, "sample_maximum",
                "Sample maximum from zero (acc 0x15558); physical source and unit unverified."};

    // 2. 6 granite-common-known-raw words
    case 259:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/259", "granite-common-known-raw",
                "Firmware target 0 configuration A (averaged)", "unverified", 0xa55cu, "configuration",
                "Target 0 config A (acc 0x15598); absent target may retain old value; unit unverified."};
    case 260:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/260", "granite-common-known-raw",
                "Firmware target 1 configuration A (averaged)", "unverified", 0xa564u, "configuration",
                "Target 1 config A (acc 0x1559c); absent target may retain old value; unit unverified."};
    case 261:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/261", "granite-common-known-raw",
                "Firmware target 0 configuration B (averaged)", "unverified", 0xa56cu, "configuration",
                "Target 0 config B (acc 0x155a0); absent target may retain old value; unit unverified."};
    case 262:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/262", "granite-common-known-raw",
                "Firmware target 1 configuration B (averaged)", "unverified", 0xa574u, "configuration",
                "Target 1 config B (acc 0x155a4); absent target may retain old value; unit unverified."};
    case 269:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/269", "granite-common-known-raw",
                "Local configuration C mirror", "unverified", 0xc27cu, "configuration",
                "Direct 32-bit local mirror vs 8-bit submitted code; not averaged; no device readback."};
    case 294:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/common/294", "granite-common-known-raw",
                "SMU service reply word", "unverified", 0x37ff4u, "service_reply",
                "External SMU 0x37db8/0x37ff4 reply payload; upstream producer unresolved (granite/upstream-reply)."};

    // 3. 41 unit/count/ASCII-anchored common words (static SMU 98.84.0 reference)
    case 19:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                "Shared voltage request mirror (averaged)", "V", 0x8c34u, "request_mirror",
                "Static SMU 98.84.0 reference unit; not independent voltage measurement."};
    case 64:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                "SVI channel 0 current (sample maximum)", "A", 0xa628u, "sample_maximum",
                "Static SMU 98.84.0 reference unit; physical rail and freshness unverified."};
    case 271:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                "Shared voltage request mirror (sample maximum)", "V", 0x8c34u, "sample_maximum",
                "Static SMU 98.84.0 reference unit; software request mirror."};
    case 288:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                "Common service counter word 288", "count", 0u, "u32_counter",
                "Unsigned 32-bit raw counter word."};
    case 289:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                "Common service counter word 289", "count", 0u, "u32_counter",
                "Unsigned 32-bit raw counter word."};
    case 295:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                "AC/DC power source ASCII tag", "ascii", 0u, "ascii_tag",
                "4-byte ASCII tag; physical power source provenance unverified."};
    default:
        break;
    }

    // SVI channels 0..2: words 48..62 (15 words)
    if (index >= 48u && index <= 62u) {
        static const char *const kSviUnits[5] = {"V", "V", "A", "W", "deg C"};
        static const char *const kSviNames[15] = {
            "SVI channel 0 command mirror (averaged)", "SVI channel 0 voltage (averaged)",
            "SVI channel 0 current (averaged)", "SVI channel 0 power (averaged)", "SVI channel 0 temperature (averaged)",
            "SVI channel 1 command mirror (averaged)", "SVI channel 1 voltage (averaged)",
            "SVI channel 1 current (averaged)", "SVI channel 1 power (averaged)", "SVI channel 1 temperature (averaged)",
            "SVI channel 2 command mirror (averaged)", "SVI channel 2 voltage (averaged)",
            "SVI channel 2 current (averaged)", "SVI channel 2 power (averaged)", "SVI channel 2 temperature (averaged)"
        };
        const unsigned rel = index - 48u;
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                kSviNames[rel], kSviUnits[rel % 5u], 0u, (rel % 5u == 0u) ? "command_mirror" : "svi_telemetry",
                "Static SMU 98.84.0 reference unit; firmware channel does not identify physical rail."};
    }

    // DPM states 0..3: words 67..86 (20 words)
    if (index >= 67u && index <= 86u) {
        if (index <= 70u) {
            static const char *const kShare[4] = {
                "DPM state 0 sample share", "DPM state 1 sample share",
                "DPM state 2 sample share", "DPM state 3 sample share"
            };
            return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                    kShare[index - 67u], "%", 0u, "dpm_share",
                    "Sampling share percentage; not elapsed-time residency."};
        }
        if (index <= 74u) {
            static const char *const kClkA[4] = {
                "DPM state 0 clock policy A (FCLK candidate)", "DPM state 1 clock policy A (FCLK candidate)",
                "DPM state 2 clock policy A (FCLK candidate)", "DPM state 3 clock policy A (FCLK candidate)"
            };
            return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                    kClkA[index - 71u], "MHz", 0u, "dpm_clock",
                    "Nominal 100 MHz software frequency policy; not measured clock."};
        }
        if (index <= 78u) {
            static const char *const kClkB[4] = {
                "DPM state 0 clock policy B (UCLK candidate)", "DPM state 1 clock policy B (UCLK candidate)",
                "DPM state 2 clock policy B (UCLK candidate)", "DPM state 3 clock policy B (UCLK candidate)"
            };
            return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                    kClkB[index - 75u], "MHz", 0u, "dpm_clock",
                    "Nominal 100 MHz software frequency policy; not measured clock."};
        }
        if (index <= 82u) {
            static const char *const kClkC[4] = {
                "DPM state 0 clock policy C (MCLK candidate)", "DPM state 1 clock policy C (MCLK candidate)",
                "DPM state 2 clock policy C (MCLK candidate)", "DPM state 3 clock policy C (MCLK candidate)"
            };
            return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                    kClkC[index - 79u], "MHz", 0u, "dpm_clock",
                    "Nominal 100 MHz software frequency policy; not measured clock."};
        }
        static const char *const kVolt[4] = {
            "DPM state 0 voltage policy", "DPM state 1 voltage policy",
            "DPM state 2 voltage policy", "DPM state 3 voltage policy"
        };
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "granite-common-unit-anchored",
                kVolt[index - 83u], "V", 0u, "dpm_voltage",
                "Software voltage policy; not measured voltage or setting readback."};
    }

    // 4. All remaining 241 unlabelled common words
    return {GranitePmWordClass::UnlabelledRawWord, "", "granite-common-unlabelled",
            "", "unverified", 0u, "unlabelled_raw",
            "No semantic label in Linux ELF (0x620105/0x620205 absent) or SMU 98.84.0; raw binary32 + hex only."};
}

struct ArrayRowMeta {
    GranitePmWordClass cls;
    const char *gapId;
    const char *name;
    const char *unit;
    std::uint32_t mp5Addr;
    const char *producerKind;
    const char *note;
};

ArrayRowMeta classifyCoreRow(unsigned row) {
    switch (row) {
    case 0:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/core/0",
                "Core corrected model (averaged)", "unverified", 0x11a28u, "model",
                "Blended exp+poly*voltage model (0xa38c independent of SVI watts 0xa388); unit unverified."};
    case 1:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core voltage model (averaged)",
                "V", 0u, "voltage_model", "Static MP5 98.84.0 reference unit; not measured rail voltage."};
    case 2:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core temperature (sensor maximum, averaged)",
                "deg C", 0u, "temperature", "Static MP5 98.84.0 reference unit."};
    case 3:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core divider frequency model (averaged)",
                "GHz", 0u, "frequency_model", "Static MP5 98.84.0 reference unit."};
    case 4:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/core/4",
                "Core counter rate A (averaged)", "unverified", 0x11b0cu, "counter_rate",
                "Counter +0x28 *100/elapsed*0.001; timer 0x32001c0 rate & event unverified; gated-zero quirk."};
    case 5:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "C0 residency candidate (averaged)",
                "%", 0u, "residency", "Static MP5 98.84.0 reference unit."};
    case 6:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "CC1 residency candidate (averaged)",
                "%", 0u, "residency", "Static MP5 98.84.0 reference unit."};
    case 7:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "CC6 residency candidate (averaged)",
                "%", 0u, "residency", "Static MP5 98.84.0 reference unit."};
    case 8:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core firmware code A (averaged)",
                "code", 0u, "firmware_code", "Static MP5 98.84.0 code representation."};
    case 9:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core request policy A (averaged)",
                "GHz", 0u, "frequency_policy", "Static MP5 98.84.0 reference unit."};
    case 10:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core request policy B (averaged)",
                "GHz", 0u, "frequency_policy", "Static MP5 98.84.0 reference unit."};
    case 11:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core firmware code B (averaged)",
                "code", 0u, "firmware_code", "Static MP5 98.84.0 code representation."};
    case 12:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/core/12",
                "Core counter rate B (averaged)", "unverified", 0x11b10u, "counter_rate",
                "Counter +0x30 *100/elapsed (no 0.001 factor); timer rate & event unverified; gated-zero quirk."};
    case 13:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core counter fraction A (averaged)",
                "ratio", 0u, "counter_ratio", "Static MP5 98.84.0 ratio representation."};
    case 14:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core counter fraction B (averaged)",
                "ratio", 0u, "counter_ratio", "Static MP5 98.84.0 ratio representation."};
    case 15:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core counter percentage A (averaged)",
                "%", 0u, "counter_percent", "Static MP5 98.84.0 percentage representation."};
    case 16:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "Core counter percentage B (averaged)",
                "%", 0u, "counter_percent", "Static MP5 98.84.0 percentage representation."};
    default:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "",
                "Core counter percentage C (averaged, may retain old value)",
                "%", 0u, "counter_percent", "Static MP5 98.84.0 percentage representation."};
    }
}

ArrayRowMeta classifyTargetRow(unsigned row) {
    switch (row) {
    case 0:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/target/0",
                "CCD model A (averaged)", "unverified", 0x12804u, "model",
                "Enters 0xa38c reduction independent of SVI watts; model coefficients & unit unverified."};
    case 1:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/target/1",
                "CCD corrected model B (averaged)", "unverified", 0x12848u, "model",
                "Enters 0xa38c reduction independent of SVI watts; model coefficients & unit unverified."};
    case 2:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/target/2",
                "CCD configuration mirror (averaged)", "unverified", 0x8030u, "configuration",
                "Broadcast threshold-alternative config mirror; physical unit & readback unverified."};
    case 3:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "CCD sensor maximum A (averaged)",
                "deg C", 0u, "temperature", "Static MP5 98.84.0 reference unit."};
    case 4:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "",
                "CCD sensor maximum B (conditional, averaged)",
                "deg C", 0u, "temperature", "Static MP5 98.84.0 reference unit."};
    case 5:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "CCD frequency model (averaged)",
                "GHz", 0u, "frequency_model", "Static MP5 98.84.0 reference unit."};
    case 6:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/target/6",
                "CCD counter rate A (averaged)", "unverified", 0x128a8u, "counter_rate",
                "Counter 0x187f134 *0.1/elapsed; timer rate & event unverified."};
    case 7:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "CCD firmware code (averaged)",
                "code", 0u, "firmware_code", "Static MP5 98.84.0 code representation."};
    case 8:
        return {GranitePmWordClass::TracedUncalibratedRaw, "granite/pm/target/8",
                "CCD scaled counter rate B (averaged)", "unverified", 0x12888u, "counter_rate",
                "Reconstructed counter (0x187f170/174/17c) *scale*100/elapsed; event & unit unverified."};
    case 9:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "",
                "CCD counter percentage (averaged, may retain old value)",
                "%", 0u, "counter_percent", "Static MP5 98.84.0 percentage representation."};
    case 10:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "CCD fused frequency policy (averaged)",
                "GHz", 0u, "frequency_policy", "Static MP5 98.84.0 reference unit."};
    default:
        return {GranitePmWordClass::CalibratedFirmwareUnit, "", "MP5 interval counter percentage (averaged)",
                "%", 0u, "counter_percent", "Static MP5 98.84.0 percentage representation."};
    }
}

const char *wordClassName(GranitePmWordClass cls) {
    switch (cls) {
    case GranitePmWordClass::CalibratedFirmwareUnit: return "calibrated_firmware_unit";
    case GranitePmWordClass::TracedUncalibratedRaw: return "traced_uncalibrated_raw";
    case GranitePmWordClass::UnlabelledRawWord: return "unlabelled_raw_word";
    }
    return "unlabelled_raw_word";
}

// ---------------------------------------------------------------------------
// Offline Board Panel Capture Decoders (board_panel_registry.h)
// ---------------------------------------------------------------------------
void decodeR8Tr5Mb2FirstApply(const Json &inputs, BoardPanelResult &result,
                              const std::map<std::string, std::string> *overrides) {
    const R8AmdExecMode mode = parseModeField(inputs);
    const bool probe6c = parseBoolField(inputs, "probe_6c", false);
    const bool checked = parseBoolField(inputs, "checked", false);
    CaptureEc ec;
    CaptureClock clk;
    if (inputs.has("enable_ec")) {
        const Json &en = inputs.at("enable_ec");
        check(en.kind == Json::Object, "Expected enable_ec object");
        ec.seed(2, 0x58, static_cast<std::uint8_t>(capture_json::uint(en.at("58"), 255)));
        ec.seed(2, 0x5c, static_cast<std::uint8_t>(capture_json::uint(en.at("5c"), 255)));
        ec.seed(2, 0x59, static_cast<std::uint8_t>(capture_json::uint(en.at("59"), 255)));
        ec.seed(2, 0x5d, static_cast<std::uint8_t>(capture_json::uint(en.at("5d"), 255)));
    }
    R8Tr5Mb2FirstRequest req;
    req.edits = parseEditsObject(inputs, overrides);
    req.enableChecked = checked;
    R8Tr5Mb2Controller ctrl(ec, clk, probe6c, mode);
    const R8Tr5Mb2FirstResult run = ctrl.applyFirst(req);
    result.panel = "tr5_mb2";
    result.error = run.error;
    result.detail = run.detail;
    if (run.error != 0) return;
    result.fields.emplace_back("exec_mode", "Execution mode",
                               mode == R8AmdExecMode::SafeHardwareWrite ? "safe" : "replay",
                               mode == R8AmdExecMode::SafeHardwareWrite ? "SafeHardwareWrite" : "FaithfulElfReplay");
    result.fields.emplace_back("pushButton_7_bound", "Linux R8 Apply BCLK slot bound", "4 slots",
                               run.pushButton7BoundOnLinuxR8 ? "true" : "false");
    for (std::size_t i = 0; i < run.fieldEvents.size(); ++i) {
        const R8Tr5FieldEvent &ev = run.fieldEvents[i];
        result.fields.emplace_back("event_" + ev.control, ev.label,
                                   ev.blocked ? ("blocked by " + ev.blocker) : ev.target,
                                   std::to_string(ev.encodedValue));
    }
    result.fields.emplace_back("enable_5c", "Enable 0x5c", hexU32(run.enable5cAfter, 2),
                               std::to_string(run.enable5cAfter));
    result.fields.emplace_back("enable_5d", "Enable 0x5d", hexU32(run.enable5dAfter, 2),
                               std::to_string(run.enable5dAfter));
    result.fields.emplace_back("pushButton", "Write", "Apply",
                               run.appliedModalShown ? "Applied!" : "Aborted");
}

void decodeR8Tr5Mb2SecondApply(const Json &inputs, BoardPanelResult &result,
                               const std::map<std::string, std::string> *overrides) {
    const R8AmdExecMode mode = parseModeField(inputs);
    const bool probe6c = parseBoolField(inputs, "probe_6c", false);
    const std::map<std::string, std::string> edits = parseEditsObject(inputs, overrides);
    CaptureEc ec;
    CaptureClock clk;
    R8Tr5Mb2Controller ctrl(ec, clk, probe6c, mode);
    const R8Tr5Mb2SecondResult run = ctrl.applySecond(lookupEdit(edits, "lineEdit_8"),
                                                      lookupEdit(edits, "lineEdit_13"));
    result.panel = "tr5_mb2";
    result.error = run.error ? run.error : run.resumeError;
    result.detail = run.detail;
    if (result.error != 0) return;
    result.fields.emplace_back("ll_addrs", "Load-line SMBus addresses",
                               hexU32(run.addresses[0], 2) + "," + hexU32(run.addresses[1], 2),
                               probe6c ? "0xac,0xb0" : "0x88,0xa0");
    for (std::size_t i = 0; i < run.fieldEvents.size(); ++i) {
        const R8Tr5FieldEvent &ev = run.fieldEvents[i];
        result.fields.emplace_back(ev.control, ev.label, ev.target, hexU32(ev.encodedValue, 4));
    }
    result.fields.emplace_back("pushButton_2", "Write", "Apply",
                               run.appliedModalShown ? "Applied!" : "Aborted");
}

void decodeR8RwEcramWrite(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *overrides) {
    const R8AmdExecMode mode = parseModeField(inputs);
    const bool authorized = parseBoolField(inputs, "authorized", true);
    const std::map<std::string, std::string> edits = parseEditsObject(inputs, overrides);
    CaptureEc ec;
    R8RwEcramController ctrl(ec, mode);
    const R8RwEcramWriteResult run = ctrl.clickWrite(lookupEdit(edits, "lineEdit"),
                                                     lookupEdit(edits, "lineEdit_2"),
                                                     lookupEdit(edits, "lineEdit_3"),
                                                     authorized);
    result.panel = "rw_ecram";
    result.error = run.error;
    result.detail = run.detail;
    if (run.error != 0) return;
    result.fields.emplace_back("ec_write_issued", "EC::Wr_ECRAM invoked",
                               run.ecWriteIssued ? "1" : "0",
                               run.ecWriteIssued ? "true" : "false");
    result.fields.emplace_back("wire_args", "Wire (bank, offset, value)",
                               hexU32(run.wireBank, 2) + "," + hexU32(run.wireOffset, 2) + "," + hexU32(run.wireValue, 2),
                               hexU32(run.wireValue, 2));
    result.fields.emplace_back("first_value_armed", "first_value_armed [this+0x30]",
                               run.stateAfter.firstValueArmed ? "1" : "0",
                               run.stateAfter.firstValueArmed ? "true" : "false");
    result.fields.emplace_back("cached_bank", "cached_bank [this+0x44]",
                               std::to_string(run.stateAfter.cachedBank),
                               std::to_string(run.stateAfter.cachedBank));
    result.fields.emplace_back("modal", run.modalTitle,
                               run.modalIsWarning ? "warning" : "information",
                               run.modalText);
}

void decodeR8Mbec1405Boundary(const Json &inputs, BoardPanelResult &result,
                              const std::map<std::string, std::string> *overrides) {
    check(!overrides, "WRX90E mbec-1405 boundary diagnostics are strictly read-only");
    // Reject any attempt to claim fabricated calibration/pinout/clock facts.
    check(!parseBoolField(inputs, "physical_pin_and_unit_verified", false),
          "Fabricated physical_pin_and_unit_verified=true is prohibited");
    check(!parseBoolField(inputs, "timer_clock_hz_verified", false),
          "Fabricated timer_clock_hz_verified=true is prohibited");
    check(!parseBoolField(inputs, "normal_callers_verified", false),
          "Fabricated normal_callers_verified=true is prohibited");
    check(!parseBoolField(inputs, "selector_9d79_caller_verified", false),
          "Fabricated selector_9d79_caller_verified=true is prohibited");
    result.panel = "wrx90e_mbec_1405_boundary";
    const std::vector<R8Mbec1405BoundaryRecord> &recs = r8Wrx90Mbec1405Boundaries();
    for (std::size_t i = 0; i < recs.size(); ++i) {
        result.fields.emplace_back(recs[i].gapId, recs[i].title,
                                   recs[i].verifiedStaticEvidence,
                                   recs[i].resolved ? "resolved" : "unresolved");
    }
    result.fields.emplace_back("new_elf_mbec_evidence_added", "New Linux ELF MBEC evidence", "0", "false");
    result.fields.emplace_back("external_1405_capsule_present", "External ASUS 1405 capsule present", "0", "false");
    result.detail = "All 4 WRX90E mbec-1405/* items remain verified external-firmware/hardware boundaries.";
}

void decodeR8Tr5MbFirstApply(const Json &inputs, BoardPanelResult &result,
                             const std::map<std::string, std::string> *overrides) {
    R8Tr5MbFallbackConfig cfg;
    cfg.mode = parseModeField(inputs);
    cfg.probe6c = parseBoolField(inputs, "probe_6c", false);
    cfg.probeD2 = parseBoolField(inputs, "probe_d2", false);
    cfg.probe88 = parseBoolField(inputs, "probe_88", true);
    cfg.probeA0 = parseBoolField(inputs, "probe_a0", true);
    CaptureEc ec;
    CaptureSmb fchSmb;
    CaptureBus bus;
    if (inputs.has("enable_ec")) {
        const Json &en = inputs.at("enable_ec");
        check(en.kind == Json::Object, "Expected enable_ec object");
        ec.seed(2, 0x58, static_cast<std::uint8_t>(capture_json::uint(en.at("58"), 255)));
        ec.seed(2, 0x5c, static_cast<std::uint8_t>(capture_json::uint(en.at("5c"), 255)));
        ec.seed(2, 0x59, static_cast<std::uint8_t>(capture_json::uint(en.at("59"), 255)));
        ec.seed(2, 0x5d, static_cast<std::uint8_t>(capture_json::uint(en.at("5d"), 255)));
    }
    R8Tr5MbFirstRequest req;
    req.edits = parseEditsObject(inputs, overrides);
    req.enableChecked = parseBoolField(inputs, "checked", false);
    R8Tr5MbFallbackController ctrl(ec, fchSmb, bus, cfg);
    const R8Tr5MbFirstResult run = ctrl.applyFirst(req);
    result.panel = "tr5_mb";
    result.error = run.error ? run.error : run.resumeError;
    result.detail = run.detail;
    if (result.error != 0) return;
    for (std::size_t i = 0; i < run.fieldEvents.size(); ++i) {
        const R8Tr5FieldEvent &ev = run.fieldEvents[i];
        result.fields.emplace_back("event_" + ev.control, ev.label,
                                   ev.blocked ? ("blocked by " + ev.blocker) : ev.target,
                                   std::to_string(ev.encodedValue));
    }
    result.fields.emplace_back("enable_5d", "Enable 0x5d", hexU32(run.enable5dAfter, 2),
                               std::to_string(run.enable5dAfter));
    result.fields.emplace_back("pushButton", "Write", "Apply",
                               run.appliedModalShown ? "Applied!" : "Aborted");
}

void decodeR8Tr5MbSecondApply(const Json &inputs, BoardPanelResult &result,
                              const std::map<std::string, std::string> *overrides) {
    R8Tr5MbFallbackConfig cfg;
    cfg.mode = parseModeField(inputs);
    cfg.probe6c = parseBoolField(inputs, "probe_6c", false);
    cfg.probe88 = parseBoolField(inputs, "probe_88", true);
    cfg.probeA0 = parseBoolField(inputs, "probe_a0", true);
    cfg.vrmParentTr5LlFlag = parseBoolField(inputs, "vrm_parent_tr5_ll", false);
    CaptureEc ec;
    CaptureSmb fchSmb;
    CaptureBus bus;
    R8Tr5MbSecondRequest req;
    req.edits = parseEditsObject(inputs, overrides);
    R8Tr5MbFallbackController ctrl(ec, fchSmb, bus, cfg);
    const R8Tr5MbSecondResult run = ctrl.applySecond(req);
    result.panel = "tr5_mb";
    result.error = run.error ? run.error : run.resumeError;
    result.detail = run.detail;
    if (result.error != 0) return;
    result.fields.emplace_back("v0_v1_addrs", "Load-line VRM addresses",
                               hexU32(run.v0AddrUsed, 2) + "," + hexU32(run.v1AddrUsed, 2),
                               hexU32(run.v0AddrUsed, 2) + "," + hexU32(run.v1AddrUsed, 2));
    result.fields.emplace_back("legacy_lineEdit_15_bug", "lineEdit_15->lineEdit_13 bug triggered",
                               run.legacyLineEdit15BugTriggered ? "1" : "0",
                               run.legacyLineEdit15BugTriggered ? "true" : "false");
    for (std::size_t i = 0; i < run.fieldEvents.size(); ++i) {
        const R8Tr5FieldEvent &ev = run.fieldEvents[i];
        result.fields.emplace_back(ev.control, ev.label, ev.target, hexU32(ev.encodedValue, 4));
    }
    result.fields.emplace_back("pushButton_2", "Write", "Apply",
                               run.appliedModalShown ? "Applied!" : "Aborted");
}

void decodeR8Tr5MbBclkApply(const Json &inputs, BoardPanelResult &result,
                            const std::map<std::string, std::string> *overrides) {
    R8Tr5MbFallbackConfig cfg;
    cfg.mode = parseModeField(inputs);
    cfg.probeD2 = parseBoolField(inputs, "probe_d2", false);
    CaptureEc ec;
    CaptureSmb fchSmb;
    CaptureBus bus;
    if (inputs.has("fch")) {
        const Json &fch = inputs.at("fch");
        check(fch.kind == Json::Object, "Expected fch object");
        bus.mem[cfg.fchMiscBase + 0x08u] = capture_json::word(fch.at("08"));
        bus.mem[cfg.fchMiscBase + 0x10u] = capture_json::word(fch.at("10"));
        bus.mem[cfg.fchMiscBase + 0x40u] = capture_json::word(fch.at("40"));
    }
    if (inputs.has("strap")) {
        const unsigned strapBit = capture_json::uint(inputs.at("strap"), 1);
        bus.mem[cfg.fchMiscBase + 0xacu] = static_cast<std::uint64_t>(strapBit) << 23;
    }
    if (inputs.has("scratch0")) bus.smn[0x13b00068u] = capture_json::word(inputs.at("scratch0"));
    if (inputs.has("scratch1")) bus.smn[0x13b0006cu] = capture_json::word(inputs.at("scratch1"));
    const std::map<std::string, std::string> edits = parseEditsObject(inputs, overrides);
    R8Tr5MbFallbackController ctrl(ec, fchSmb, bus, cfg);
    const R8Tr5MbBclkResult run = ctrl.applyBclk(lookupEdit(edits, "d1_5"), lookupEdit(edits, "d1_6"));
    result.panel = "tr5_mb";
    result.error = run.error;
    result.detail = run.detail;
    if (run.error != 0) return;
    result.fields.emplace_back("bclk_path", "BCLK path",
                               run.usedExternalClockGen ? "external_d2" : "internal_fch",
                               run.usedExternalClockGen ? "External 0xd2" : "Internal FCH MMIO");
    result.fields.emplace_back("modal_shown", "Modal shown", "0", run.appliedModalShown ? "true" : "false");
    result.fields.emplace_back("refresh_called", "Refresh called", "0", run.refreshCalled ? "true" : "false");
    if (run.usedExternalClockGen) {
        result.fields.emplace_back("scratch0", "Scratch0", "0x13b00068", hexU32(run.scratch0Word));
        result.fields.emplace_back("scratch1", "Scratch1", "0x13b0006c", hexU32(run.scratch1Word));
    } else {
        result.fields.emplace_back("fch_10", "FCH+0x10", "0x10", hexU32(run.fchReg10After));
    }
}

void decodeR8GranitePmRawAudit(const Json &inputs, BoardPanelResult &result,
                               const std::map<std::string, std::string> *overrides) {
    check(!overrides, "Granite Ridge PM raw audit is strictly read-only");
    // Reject any capture attempting to override mandatory false provenance flags.
    check(!parseBoolField(inputs, "same_boot_verified", false),
          "Capture cannot assert same_boot_verified=true without live hardware provenance");
    check(!parseBoolField(inputs, "mp5_commit_verified", false),
          "Capture cannot assert mp5_commit_verified=true without live hardware provenance");
    check(!parseBoolField(inputs, "physical_core_binding_verified", false),
          "Capture cannot assert physical_core_binding_verified=true");
    check(!parseBoolField(inputs, "physical_unit_verified", false),
          "Capture cannot assert physical_unit_verified=true");
    check(!parseBoolField(inputs, "runtime_write_enabled", false),
          "Capture cannot assert runtime_write_enabled=true on Granite PM telemetry");

    const std::uint32_t version = capture_json::word(inputs.at("version"));
    const Json &rawHex = inputs.at("raw_hex");
    check(rawHex.kind == Json::String, "Expected raw_hex string");
    const std::vector<std::uint8_t> bytes = decodeHexBytes(rawHex.text);
    AmdPmOptions opts;
    if (inputs.has("bclk_mhz") && inputs.at("bclk_mhz").kind != Json::Null) {
        opts.hasBclk = true;
        check(inputs.at("bclk_mhz").kind == Json::Number, "Expected numeric bclk_mhz");
        opts.bclkMHz = boardQtToDouble(inputs.at("bclk_mhz").text);
    }
    const GranitePmRawAudit audit = classifyGranitePmRawAudit(bytes, version, opts);
    result.panel = "x870e_granite_pm_raw_audit";
    result.error = (audit.error == -EDOM) ? 0 : audit.error;
    result.detail = audit.detail;
    if (result.error != 0) return;
    result.fields.emplace_back("version", "PM Table Version", hexU32(audit.version), hexU32(audit.version));
    result.fields.emplace_back("common_partition", "Common word partition (unit/traced/unlabelled)",
                               "301",
                               std::to_string(audit.unitAnchoredCommonCount) + "/" +
                               std::to_string(audit.tracedUncalibratedCommonCount) + "/" +
                               std::to_string(audit.unlabelledCommonCount));
    result.fields.emplace_back("array_partition", "Array row partition (unit/traced)",
                               "30",
                               std::to_string(audit.unitAnchoredArrayRowCount) + "/" +
                               std::to_string(audit.tracedUncalibratedArrayRowCount));
    result.fields.emplace_back("non_finite_words", "Non-finite (-EDOM) words preserved",
                               std::to_string(audit.nonFiniteWordCount),
                               std::to_string(audit.nonFiniteWordCount));
    result.fields.emplace_back("same_boot_verified", "Same-boot verified", "false", "false");
    result.fields.emplace_back("mp5_commit_verified", "MP5 commit verified", "false", "false");
    result.fields.emplace_back("physical_core_binding_verified", "Physical core binding verified", "false", "false");
    result.fields.emplace_back("physical_unit_verified", "Physical unit verified", "false", "false");
    result.fields.emplace_back("runtime_write_enabled", "Runtime write enabled", "false", "false");
    result.fields.emplace_back("audit_json", "Structured audit JSON", "granite-raw-audit",
                               granitePmRawAuditJson(audit));
}

void decodeR8GraniteXUnknownBoundary(const Json &inputs, BoardPanelResult &result,
                                     const std::map<std::string, std::string> *overrides) {
    check(!overrides, "X870E x-unknown boundary diagnostics are strictly read-only");
    check(!parseBoolField(inputs, "same_boot_verified", false),
          "Fabricated same_boot_verified=true is prohibited");
    check(!parseBoolField(inputs, "mp5_commit_verified", false),
          "Fabricated mp5_commit_verified=true is prohibited");
    check(!parseBoolField(inputs, "physical_core_binding_verified", false),
          "Fabricated physical_core_binding_verified=true is prohibited");
    check(!parseBoolField(inputs, "physical_unit_verified", false),
          "Fabricated physical_unit_verified=true is prohibited");
    check(!parseBoolField(inputs, "runtime_write_enabled", false),
          "Fabricated runtime_write_enabled=true is prohibited");
    result.panel = "x870e_granite_x_unknown";
    const std::vector<GraniteOpenBoundaryRecord> &recs = r8GraniteXUnknownBoundaries();
    for (std::size_t i = 0; i < recs.size(); ++i) {
        result.fields.emplace_back(recs[i].gapId, recs[i].title,
                                   recs[i].staticEvidence,
                                   recs[i].resolved ? "resolved" : "unresolved");
    }
    result.fields.emplace_back("same_boot_verified", "Same-boot verified", "false", "false");
    result.fields.emplace_back("mp5_commit_verified", "MP5 commit verified", "false", "false");
    result.fields.emplace_back("physical_core_binding_verified", "Physical core binding verified", "false", "false");
    result.fields.emplace_back("physical_unit_verified", "Physical unit verified", "false", "false");
    result.fields.emplace_back("runtime_write_enabled", "Runtime write enabled", "false", "false");
    result.detail = "All 4 X870E x-unknown items remain unresolved hardware/firmware boundaries.";
}

} // namespace

// ===========================================================================
// 1. Direct-Port EC Client (R8AmdEcPortClient)
// ===========================================================================
R8AmdEcPortClient::R8AmdEcPortClient(R8LowLevelBus &bus, const R8AmdEcPortConfig &config)
    : bus_(bus), config_(config) {}

int R8AmdEcPortClient::waitFree() {
    const unsigned maxPolls = config_.limits.maxStatusPolls > 0 ? config_.limits.maxStatusPolls : 1u;
    for (unsigned poll = 0; poll < maxPolls; ++poll) {
        int rc = bus_.checkpoint();
        if (rc != 0) return rc;
        std::uint32_t st = 0xffu;
        rc = bus_.ioRead(0x66, 1, st);
        ++stats_.waitFreePolls;
        if (rc != 0) return rc;
        if ((st & 0x02u) == 0u) return 0;
        if (poll + 1u < maxPolls && config_.limits.pollDelayUs > 0u) {
            rc = bus_.clock().delayUs(config_.limits.pollDelayUs);
            if (rc != 0) return rc;
        }
    }
    return -ETIMEDOUT;
}

int R8AmdEcPortClient::waitObf(std::uint8_t &out) {
    out = 0;
    const unsigned retries = config_.limits.maxObfRetries;
    for (unsigned i = 0; i <= retries; ++i) {
        int rc = bus_.checkpoint();
        if (rc != 0) return rc;
        std::uint32_t st = 0xffu;
        rc = bus_.ioRead(0x66, 1, st);
        ++stats_.waitObfPolls;
        if (rc == 0 && (st & 0x01u) != 0u) {
            std::uint32_t data = 0;
            rc = bus_.ioRead(0x62, 1, data);
            if (rc != 0) return rc;
            out = static_cast<std::uint8_t>(data & 0xffu);
            return 0;
        }
        if (rc != 0 && config_.mode == R8AmdExecMode::SafeHardwareWrite) return rc;
        if (i < retries) {
            const std::uint32_t delay = (config_.mode == R8AmdExecMode::FaithfulElfReplay)
                ? config_.obfDelayUs
                : config_.limits.pollDelayUs;
            if (delay > 0u) {
                rc = bus_.clock().delayUs(delay);
                if (rc != 0) return rc;
            }
        }
    }
    return -ETIMEDOUT;
}

int R8AmdEcPortClient::selectBank(std::uint8_t bank) {
    int rc = waitFree();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(0x66, 1, 0x81u);
    if (rc != 0) return rc;
    rc = waitFree();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(0x62, 1, 0xffu);
    if (rc != 0) return rc;
    rc = waitFree();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(0x62, 1, bank);
    if (rc != 0) return rc;
    return waitFree();
}

int R8AmdEcPortClient::writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) {
    int rc = selectBank(bank);
    if (rc != 0) return rc;
    rc = bus_.ioWrite(0x66, 1, 0x81u);
    if (rc != 0) return rc;
    rc = waitFree();
    if (rc != 0) return rc;
    rc = bus_.ioWrite(0x62, 1, offset);
    if (rc != 0) return rc;
    rc = waitFree();
    if (rc != 0) return rc;
    return bus_.ioWrite(0x62, 1, value);
}

int R8AmdEcPortClient::readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) {
    out = 0;
    int rc = selectBank(bank);
    if (rc != 0) return rc;
    const unsigned attempts = config_.maxReadAttempts > 0 ? config_.maxReadAttempts : 1u;
    for (unsigned attempt = 0; attempt < attempts; ++attempt) {
        if (attempt > 0u && config_.mode == R8AmdExecMode::SafeHardwareWrite) {
            rc = waitFree();
            if (rc != 0) {
                out = 0;
                return rc;
            }
        }
        rc = bus_.ioWrite(0x66, 1, 0x80u);
        if (rc != 0) return rc;
        rc = waitFree();
        if (rc != 0) return rc;
        rc = bus_.ioWrite(0x62, 1, offset);
        if (rc != 0) return rc;
        rc = waitFree();
        if (rc != 0) return rc;
        rc = waitObf(out);
        if (rc == 0) return 0;
        if (rc != -ETIMEDOUT) return rc;
        if (attempt + 1u < attempts) ++stats_.readRetries;
    }
    out = 0;
    return -ETIMEDOUT;
}

int R8AmdEcPortClient::readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) {
    out = 0;
    if (offset == 0xffu) return -EINVAL;
    std::uint8_t lo = 0, hi = 0;
    int rc = readEcRamByte(bank, offset, lo);
    if (rc != 0) return rc;
    rc = readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
    if (rc != 0) return rc;
    out = static_cast<std::uint16_t>(lo | (static_cast<unsigned>(hi) << 8));
    return 0;
}

int R8AmdEcPortClient::writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) {
    if (offset == 0xffu) return -EINVAL;
    int rc = writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xffu));
    if (rc != 0) return rc;
    return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                          static_cast<std::uint8_t>((value >> 8) & 0xffu));
}

int R8AmdEcPortClient::stopEc() { return writeEcRamByte(4, 0x00, 0x00); }
int R8AmdEcPortClient::startEc() { return writeEcRamByte(4, 0x00, 0x02); }

int R8AmdEcPortClient::pollBank0Smbus(std::uint8_t &statusOut, bool &restartRequested) {
    statusOut = 0;
    restartRequested = false;
    const unsigned maxPolls = config_.maxSmbusPolls > 0 ? config_.maxSmbusPolls : 1u;
    for (unsigned poll = 0; poll < maxPolls; ++poll) {
        std::uint8_t st = 0;
        const int rc = readEcRamByte(0, 0x01, st);
        if (rc != 0) return rc;
        ++stats_.smbusPolls;
        statusOut = st;
        if ((st & 0x80u) != 0u) {
            if (config_.mode == R8AmdExecMode::FaithfulElfReplay && poll == 50u) {
                restartRequested = true;
                ++stats_.smbusLegacyRestarts;
                return 0;
            }
            if (config_.mode == R8AmdExecMode::SafeHardwareWrite && (st & 0x1fu) != 0u) return -EIO;
            return 0;
        }
        if (poll + 1u >= maxPolls) {
            stats_.smbusTimedOut = true;
            return (config_.mode == R8AmdExecMode::SafeHardwareWrite) ? -ETIMEDOUT : 0;
        }
        if (config_.smbusPollDelayUs > 0u) {
            const int drc = bus_.clock().delayUs(config_.smbusPollDelayUs);
            if (drc != 0) return drc;
        }
    }
    stats_.smbusTimedOut = true;
    return -ETIMEDOUT;
}

int R8AmdEcPortClient::readEcI2c(std::uint8_t addr, std::uint8_t reg,
                                 std::uint8_t *buf, std::size_t len) {
    if (!buf || len == 0u || len > 32u) return -EINVAL;
    std::memset(buf, 0, len);
    const unsigned maxSubmissions = (config_.mode == R8AmdExecMode::FaithfulElfReplay)
        ? (1u + config_.maxLegacySmbusRestarts) : 1u;
    for (unsigned sub = 0; sub < maxSubmissions; ++sub) {
        int rc = writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = writeEcRamByte(0, 0x24, static_cast<std::uint8_t>(len));
        if (rc != 0) return rc;
        rc = writeEcRamByte(0, 0x00, 0x31u);
        if (rc != 0) return rc;
        std::uint8_t st = 0;
        bool restart = false;
        rc = pollBank0Smbus(st, restart);
        if (rc != 0) {
            (void)writeEcRamByte(0, 0x24, 0x00u);
            return rc;
        }
        if (restart && sub + 1u < maxSubmissions) continue;
        rc = writeEcRamByte(0, 0x24, static_cast<std::uint8_t>(len));
        if (rc != 0) return rc;
        for (std::size_t i = 0; i < len; ++i) {
            rc = readEcRamByte(0, static_cast<std::uint8_t>(4u + i), buf[i]);
            if (rc != 0) {
                std::memset(buf, 0, len);
                (void)writeEcRamByte(0, 0x24, 0x00u);
                return rc;
            }
        }
        return writeEcRamByte(0, 0x24, 0x00u);
    }
    return -ETIMEDOUT;
}

int R8AmdEcPortClient::writeEcI2c(std::uint8_t addr, std::uint8_t reg,
                                  const std::uint8_t *buf, std::size_t len) {
    if (!buf || len == 0u || len > 32u) return -EINVAL;
    const unsigned maxSubmissions = (config_.mode == R8AmdExecMode::FaithfulElfReplay)
        ? (1u + config_.maxLegacySmbusRestarts) : 1u;
    for (unsigned sub = 0; sub < maxSubmissions; ++sub) {
        int rc = writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = writeEcRamByte(0, 0x24, static_cast<std::uint8_t>(len));
        if (rc != 0) return rc;
        for (std::size_t i = 0; i < len; ++i) {
            rc = writeEcRamByte(0, static_cast<std::uint8_t>(4u + i), buf[i]);
            if (rc != 0) {
                (void)writeEcRamByte(0, 0x24, 0x00u);
                return rc;
            }
        }
        rc = writeEcRamByte(0, 0x00, 0x30u);
        if (rc != 0) {
            (void)writeEcRamByte(0, 0x24, 0x00u);
            return rc;
        }
        std::uint8_t st = 0;
        bool restart = false;
        rc = pollBank0Smbus(st, restart);
        if (rc != 0) {
            (void)writeEcRamByte(0, 0x24, 0x00u);
            return rc;
        }
        if (restart && sub + 1u < maxSubmissions) continue;
        return writeEcRamByte(0, 0x24, 0x00u);
    }
    return -ETIMEDOUT;
}

// ===========================================================================
// 2. EC-SMBus Protocol Client (R8AmdEcSmbusClient)
// ===========================================================================
R8AmdEcSmbusClient::R8AmdEcSmbusClient(R8EcTransport &ec, R8Clock &clock, R8AmdExecMode mode,
                                       unsigned maxPolls, std::uint32_t pollDelayUs,
                                       unsigned maxLegacyRestarts)
    : ec_(ec), clock_(clock), mode_(mode),
      maxPolls_(maxPolls > 0 ? maxPolls : 1u),
      pollDelayUs_(pollDelayUs),
      maxLegacyRestarts_(maxLegacyRestarts) {}

int R8AmdEcSmbusClient::pollCompletion(std::uint8_t &statusOut, bool &restartRequested) {
    statusOut = 0;
    restartRequested = false;
    for (unsigned poll = 0; poll < maxPolls_; ++poll) {
        std::uint8_t st = 0;
        const int rc = ec_.readEcRamByte(0, 0x01, st);
        if (rc != 0) return rc;
        ++stats_.totalPolls;
        stats_.lastStatus = st;
        statusOut = st;
        if ((st & 0x80u) != 0u) {
            // legacy_quirk ecsmb_poll_50_restarts_transaction (ebx == 0x32 -> restart)
            if (mode_ == R8AmdExecMode::FaithfulElfReplay && poll == 50u) {
                restartRequested = true;
                ++stats_.legacyPoll50Restarts;
                return 0;
            }
            if (mode_ == R8AmdExecMode::SafeHardwareWrite && (st & 0x1fu) != 0u) return -EIO;
            return 0;
        }
        if (poll + 1u >= maxPolls_) {
            ++stats_.timeoutCount;
            return (mode_ == R8AmdExecMode::SafeHardwareWrite) ? -ETIMEDOUT : 0;
        }
        if (pollDelayUs_ > 0u) {
            const int drc = clock_.delayUs(pollDelayUs_);
            if (drc != 0) return drc;
        }
    }
    ++stats_.timeoutCount;
    return -ETIMEDOUT;
}

int R8AmdEcSmbusClient::probeDevice(std::uint8_t addr, bool &present, std::uint8_t &rawStatus) {
    present = false;
    rawStatus = 0;
    int rc = ec_.writeEcRamByte(0, 0x28, 0x00);
    if (rc != 0) return rc;
    rc = ec_.writeEcRamByte(0, 0x02, addr);
    if (rc != 0) return rc;
    rc = ec_.writeEcRamByte(0, 0x03, 0x00);
    if (rc != 0) return rc;
    rc = ec_.writeEcRamByte(0, 0x00, 0x07);
    if (rc != 0) return rc;
    if (mode_ == R8AmdExecMode::FaithfulElfReplay) {
        // Original is_device_ecsmb (0x3aea90) reads status immediately without waiting for bit 7.
        rc = ec_.readEcRamByte(0, 0x01, rawStatus);
        if (rc != 0) return rc;
        present = (rawStatus & 0x1fu) == 0u;
        return 0;
    }
    bool restart = false;
    rc = pollCompletion(rawStatus, restart);
    if (rc == -EIO) {
        // Completed with device error bits set -> clean Miss.
        present = false;
        return 0;
    }
    if (rc != 0) return rc;
    present = ((rawStatus & 0x80u) != 0u) && ((rawStatus & 0x1fu) == 0u);
    return 0;
}

int R8AmdEcSmbusClient::writeByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t value) {
    const unsigned maxSub = (mode_ == R8AmdExecMode::FaithfulElfReplay) ? (1u + maxLegacyRestarts_) : 1u;
    for (unsigned sub = 0; sub < maxSub; ++sub) {
        int rc = ec_.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x04, value);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x00, 0x06);
        if (rc != 0) return rc;
        std::uint8_t st = 0;
        bool restart = false;
        rc = pollCompletion(st, restart);
        if (rc != 0) return rc;
        if (!restart) return 0;
    }
    return (mode_ == R8AmdExecMode::SafeHardwareWrite) ? -ETIMEDOUT : 0;
}

int R8AmdEcSmbusClient::readByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out) {
    out = 0;
    const unsigned maxSub = (mode_ == R8AmdExecMode::FaithfulElfReplay) ? (1u + maxLegacyRestarts_) : 1u;
    for (unsigned sub = 0; sub < maxSub; ++sub) {
        int rc = ec_.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x00, 0x07);
        if (rc != 0) return rc;
        std::uint8_t st = 0;
        bool restart = false;
        rc = pollCompletion(st, restart);
        if (rc != 0) return rc;
        if (!restart) return ec_.readEcRamByte(0, 0x04, out);
    }
    return (mode_ == R8AmdExecMode::SafeHardwareWrite) ? -ETIMEDOUT : ec_.readEcRamByte(0, 0x04, out);
}

int R8AmdEcSmbusClient::writeWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t value) {
    const unsigned maxSub = (mode_ == R8AmdExecMode::FaithfulElfReplay) ? (1u + maxLegacyRestarts_) : 1u;
    for (unsigned sub = 0; sub < maxSub; ++sub) {
        int rc = ec_.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x04, static_cast<std::uint8_t>(value & 0xffu));
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x05, static_cast<std::uint8_t>((value >> 8) & 0xffu));
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x00, 0x08);
        if (rc != 0) return rc;
        std::uint8_t st = 0;
        bool restart = false;
        rc = pollCompletion(st, restart);
        if (rc != 0) return rc;
        if (!restart) return 0;
    }
    return (mode_ == R8AmdExecMode::SafeHardwareWrite) ? -ETIMEDOUT : 0;
}

int R8AmdEcSmbusClient::readWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t &out) {
    out = 0;
    const unsigned maxSub = (mode_ == R8AmdExecMode::FaithfulElfReplay) ? (1u + maxLegacyRestarts_) : 1u;
    for (unsigned sub = 0; sub < maxSub; ++sub) {
        int rc = ec_.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x00, 0x09);
        if (rc != 0) return rc;
        std::uint8_t st = 0;
        bool restart = false;
        rc = pollCompletion(st, restart);
        if (rc != 0) return rc;
        if (!restart) {
            std::uint8_t lo = 0, hi = 0;
            rc = ec_.readEcRamByte(0, 0x04, lo);
            if (rc != 0) return rc;
            rc = ec_.readEcRamByte(0, 0x05, hi);
            if (rc != 0) return rc;
            out = static_cast<std::uint16_t>(lo | (static_cast<unsigned>(hi) << 8));
            return 0;
        }
    }
    return -ETIMEDOUT;
}

int R8AmdEcSmbusClient::writeBlock(std::uint8_t addr, std::uint8_t reg,
                                   const std::uint8_t *data, std::size_t len) {
    if (!data || len == 0u || len > 32u) return -EINVAL;
    const unsigned maxSub = (mode_ == R8AmdExecMode::FaithfulElfReplay) ? (1u + maxLegacyRestarts_) : 1u;
    for (unsigned sub = 0; sub < maxSub; ++sub) {
        int rc = ec_.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x24, static_cast<std::uint8_t>(len));
        if (rc != 0) return rc;
        for (std::size_t i = 0; i < len; ++i) {
            rc = ec_.writeEcRamByte(0, static_cast<std::uint8_t>(4u + i), data[i]);
            if (rc != 0) return rc;
        }
        rc = ec_.writeEcRamByte(0, 0x00, 0x0a);
        if (rc != 0) return rc;
        std::uint8_t st = 0;
        bool restart = false;
        rc = pollCompletion(st, restart);
        if (rc != 0) return rc;
        if (!restart) return 0;
    }
    return (mode_ == R8AmdExecMode::SafeHardwareWrite) ? -ETIMEDOUT : 0;
}

int R8AmdEcSmbusClient::writeI2cCmd(std::uint8_t addr, std::uint8_t reg,
                                    const std::uint8_t *data, std::size_t len) {
    if (!data || len == 0u || len > 32u) return -EINVAL;
    const unsigned maxSub = (mode_ == R8AmdExecMode::FaithfulElfReplay) ? (1u + maxLegacyRestarts_) : 1u;
    for (unsigned sub = 0; sub < maxSub; ++sub) {
        int rc = ec_.writeEcRamByte(0, 0x02, addr);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x03, reg);
        if (rc != 0) return rc;
        rc = ec_.writeEcRamByte(0, 0x24, static_cast<std::uint8_t>(len));
        if (rc != 0) return rc;
        for (std::size_t i = 0; i < len; ++i) {
            rc = ec_.writeEcRamByte(0, static_cast<std::uint8_t>(4u + i), data[i]);
            if (rc != 0) {
                (void)ec_.writeEcRamByte(0, 0x24, 0x00);
                return rc;
            }
        }
        rc = ec_.writeEcRamByte(0, 0x00, 0x30);
        if (rc != 0) {
            (void)ec_.writeEcRamByte(0, 0x24, 0x00);
            return rc;
        }
        std::uint8_t st = 0;
        bool restart = false;
        rc = pollCompletion(st, restart);
        if (rc != 0) {
            (void)ec_.writeEcRamByte(0, 0x24, 0x00);
            return rc;
        }
        if (!restart) return ec_.writeEcRamByte(0, 0x24, 0x00);
    }
    (void)ec_.writeEcRamByte(0, 0x24, 0x00);
    return (mode_ == R8AmdExecMode::SafeHardwareWrite) ? -ETIMEDOUT : 0;
}

// ===========================================================================
// 3. Shared TR5 Load-Line Lookup Tables
// ===========================================================================
std::uint16_t r8Tr5LoadlineWordCswtch283(unsigned level) {
    static const std::uint16_t kTable[7] = {
        0xc8c3u, 0xc8a7u, 0xc88cu, 0xc870u, 0xc835u, 0xc81cu, 0xc801u
    };
    if (level >= 2u && level <= 8u) return kTable[level - 2u];
    return 0xc8e1u;
}

std::uint16_t r8Tr5LoadlineWordVrm1928(unsigned level) {
    static const std::uint16_t kTable[7] = {
        0xc86du, 0xc860u, 0xc84du, 0xc83au, 0xc826u, 0xc813u, 0xc802u
    };
    if (level >= 2u && level <= 8u) return kTable[level - 2u];
    return 0xd040u;
}

std::uint16_t r8Tr5LoadlineWordVrm1929(unsigned level) {
    static const std::uint16_t kTable[7] = {
        0xc8bbu, 0xc88du, 0xc87eu, 0xc85eu, 0xc83fu, 0xc826u, 0xc802u
    };
    if (level >= 2u && level <= 8u) return kTable[level - 2u];
    return 0xc8e0u;
}

// ===========================================================================
// 4. WRX90E / TRX50 Named Panel Controller (tr5_mb2)
// ===========================================================================
R8Tr5Mb2Controller::R8Tr5Mb2Controller(R8EcTransport &ec, R8Clock &clock,
                                       bool probe6c, R8AmdExecMode mode)
    : ec_(ec), clock_(clock), probe6c_(probe6c), mode_(mode) {}

std::array<std::uint8_t, 2> R8Tr5Mb2Controller::loadlineAddresses() const {
    if (probe6c_) return {{0xacu, 0xb0u}};
    return {{0x88u, 0xa0u}};
}

R8Tr5Mb2FirstResult R8Tr5Mb2Controller::applyFirst(const R8Tr5Mb2FirstRequest &request) {
    R8Tr5Mb2FirstResult result;
    result.pushButton7BoundOnLinuxR8 = false;

    enum class Kind { Bank4Volt, Bank4Mc, SmbPll, SmbC1v0, Bank3Tmc, Bank4Offset };
    struct FieldSpec {
        const char *control;
        const char *label;
        Kind kind;
        std::uint8_t selectorOrCmd;
        const char *replayBlocker;
        const char *safeBlocker;
    };
    // Exact evaluation order of tr5_mb2::on_pushButton_clicked (0x9ef6f0).
    static const FieldSpec kFields[12] = {
        {"lineEdit",    "Vcore0",       Kind::Bank4Volt,   0, nullptr,      nullptr},
        {"lineEdit_2",  "VSOC",         Kind::Bank4Volt,   1, nullptr,      nullptr},
        {"lineEdit_3",  "VDDIO",        Kind::Bank4Volt,   3, nullptr,      nullptr},
        {"lineEdit_5",  "Vcore1",       Kind::Bank4Volt,   2, nullptr,      nullptr},
        {"lineEdit_7",  "MC Volt",      Kind::Bank4Mc,     4, nullptr,      nullptr},
        {"lineEdit_4",  "1.8VPLL",      Kind::SmbPll,      2, nullptr,      nullptr},
        {"lineEdit_12", "C1V0",         Kind::SmbC1v0,     1, nullptr,      nullptr},
        {"lineEdit_17", "TMC",          Kind::Bank3Tmc,    0, nullptr,      nullptr},
        {"lineEdit_20", "Core0 Offset", Kind::Bank4Offset, 0, "lineEdit",   "lineEdit"},
        {"lineEdit_21", "Soc Offset",   Kind::Bank4Offset, 1, "lineEdit_2", "lineEdit_2"},
        // legacy_quirk: ELF checks lineEdit_2 (VSOC) instead of lineEdit_3 / lineEdit_5.
        {"lineEdit_22", "Misc Offset",  Kind::Bank4Offset, 3, "lineEdit_2", "lineEdit_3"},
        {"lineEdit_23", "Core1 Offset", Kind::Bank4Offset, 2, "lineEdit_2", "lineEdit_5"}
    };

    // Pass 1 (SafeHardwareWrite): validate all non-empty inputs before touching hardware.
    if (mode_ == R8AmdExecMode::SafeHardwareWrite) {
        for (std::size_t i = 0; i < 12u; ++i) {
            const std::string text = lookupEdit(request.edits, kFields[i].control);
            if (text.empty()) continue;
            const char *blocker = kFields[i].safeBlocker;
            if (blocker && !lookupEdit(request.edits, blocker).empty()) continue;
            if (kFields[i].kind == Kind::Bank4Offset) {
                std::int32_t sv = 0;
                if (!parseStrictInt32(text, sv)) {
                    result.error = -EINVAL;
                    result.detail = std::string("Invalid signed integer in ") + kFields[i].control;
                    return result;
                }
                if (sv < -163840 || sv > 163835) {
                    result.error = -EINVAL;
                    result.detail = std::string("Signed offset out of 16-bit step range [-163840..163835] mV in ") +
                                    kFields[i].control;
                    return result;
                }
            } else {
                std::uint32_t uv = 0;
                if (!parseStrictUInt32(text, uv)) {
                    result.error = -EINVAL;
                    result.detail = std::string("Invalid unsigned integer in ") + kFields[i].control;
                    return result;
                }
                if (kFields[i].kind == Kind::Bank4Volt && (uv < 245u || ((uv - 245u) / 5u) > 0xffffu)) {
                    result.error = -EINVAL;
                    result.detail = std::string("Voltage out of [245..] mV range in ") + kFields[i].control;
                    return result;
                }
                if (kFields[i].kind == Kind::Bank4Mc && uv > 256000u) {
                    result.error = -EINVAL;
                    result.detail = "MC Volt exceeds 16-bit encoded range";
                    return result;
                }
                if (kFields[i].kind == Kind::SmbPll) {
                    std::uint8_t tmp = 0;
                    if (encodeTr5SignMagRail(uv, 1800u, 10u, mode_, tmp) != 0) {
                        result.error = -EINVAL;
                        result.detail = "1.8VPLL out of 7-bit sign-magnitude range";
                        return result;
                    }
                }
                if (kFields[i].kind == Kind::SmbC1v0) {
                    std::uint8_t tmp = 0;
                    if (encodeTr5SignMagRail(uv, 1000u, 5u, mode_, tmp) != 0) {
                        result.error = -EINVAL;
                        result.detail = "C1V0 out of 7-bit sign-magnitude range";
                        return result;
                    }
                }
                if (kFields[i].kind == Kind::Bank3Tmc && (static_cast<double>(uv) / 6.25) > 65535.0) {
                    result.error = -EINVAL;
                    result.detail = "TMC exceeds 16-bit encoded range";
                    return result;
                }
            }
        }
    }

    R8AmdEcSmbusClient smb(ec_, clock_, mode_);

    // Pass 2: execute writes in exact ELF order.
    for (std::size_t i = 0; i < 12u; ++i) {
        const FieldSpec &spec = kFields[i];
        const std::string text = lookupEdit(request.edits, spec.control);
        if (text.empty()) continue;

        const char *blocker = (mode_ == R8AmdExecMode::SafeHardwareWrite)
            ? spec.safeBlocker : spec.replayBlocker;
        R8Tr5FieldEvent ev;
        ev.control = spec.control;
        ev.label = spec.label;

        if (blocker && !lookupEdit(request.edits, blocker).empty()) {
            ev.blocked = true;
            ev.blocker = blocker;
            result.fieldEvents.push_back(ev);
            continue;
        }

        int rc = 0;
        switch (spec.kind) {
        case Kind::Bank4Volt: {
            const std::uint32_t u = static_cast<std::uint32_t>(boardQtEditNumber(text, false));
            const std::uint16_t raw = static_cast<std::uint16_t>((u - 245u) / 5u);
            ev.target = "EC[bank=4 sel=" + std::to_string(spec.selectorOrCmd) + " cmd=1]";
            ev.encodedValue = raw;
            rc = ec_.writeEcRamByte(4, 0x04, spec.selectorOrCmd);
            if (rc == 0) rc = ec_.writeEcRamByte(4, 0x07, static_cast<std::uint8_t>((raw >> 8) & 0xffu));
            if (rc == 0) rc = ec_.writeEcRamByte(4, 0x08, static_cast<std::uint8_t>(raw & 0xffu));
            if (rc == 0) rc = ec_.writeEcRamByte(4, 0x03, 0x01);
            break;
        }
        case Kind::Bank4Mc: {
            const std::uint32_t u = static_cast<std::uint32_t>(boardQtEditNumber(text, false));
            const std::int32_t raw = truncateDoubleToInt32(static_cast<double>(static_cast<std::int32_t>(u)) / 3.90625);
            const std::uint16_t raw16 = static_cast<std::uint16_t>(raw & 0xffff);
            ev.target = "EC[bank=4 sel=4 cmd=1]";
            ev.encodedValue = raw16;
            rc = ec_.writeEcRamByte(4, 0x04, 4);
            if (rc == 0) rc = ec_.writeEcRamByte(4, 0x07, static_cast<std::uint8_t>((raw16 >> 8) & 0xffu));
            if (rc == 0) rc = ec_.writeEcRamByte(4, 0x08, static_cast<std::uint8_t>(raw16 & 0xffu));
            if (rc == 0) rc = ec_.writeEcRamByte(4, 0x03, 0x01);
            break;
        }
        case Kind::SmbPll: {
            const std::uint32_t u = static_cast<std::uint32_t>(boardQtEditNumber(text, false));
            std::uint8_t b = 0;
            rc = encodeTr5SignMagRail(u, 1800u, 10u, mode_, b);
            ev.target = "EC[0,0x28]=0 + ECSMB[0x22,0x02]";
            ev.encodedValue = b;
            if (rc == 0) rc = ec_.writeEcRamByte(0, 0x28, 0x00);
            if (rc == 0) rc = smb.writeByte(0x22, 0x02, b);
            break;
        }
        case Kind::SmbC1v0: {
            const std::uint32_t u = static_cast<std::uint32_t>(boardQtEditNumber(text, false));
            std::uint8_t b = 0;
            rc = encodeTr5SignMagRail(u, 1000u, 5u, mode_, b);
            ev.target = "ECSMB[0x22,0x01]";
            ev.encodedValue = b;
            if (rc == 0) rc = smb.writeByte(0x22, 0x01, b);
            break;
        }
        case Kind::Bank3Tmc: {
            const std::uint32_t u = static_cast<std::uint32_t>(boardQtEditNumber(text, false));
            const std::int32_t raw = truncateDoubleToInt32(static_cast<double>(static_cast<std::uint64_t>(u)) / 6.25);
            const std::uint16_t raw16 = static_cast<std::uint16_t>(raw & 0xffff);
            ev.target = "EC[bank=3 0x6e/0x6f]";
            ev.encodedValue = raw16;
            rc = ec_.writeEcRamByte(3, 0x6e, static_cast<std::uint8_t>((raw16 >> 8) & 0xffu));
            if (rc == 0) rc = ec_.writeEcRamByte(3, 0x6f, static_cast<std::uint8_t>(raw16 & 0xffu));
            break;
        }
        case Kind::Bank4Offset: {
            const std::int32_t v = static_cast<std::int32_t>(boardQtEditNumber(text, true));
            const std::int32_t raw = v / 5;
            const std::uint16_t raw16 = static_cast<std::uint16_t>(raw & 0xffff);
            ev.target = "EC[bank=4 sel=" + std::to_string(spec.selectorOrCmd) + " cmd=2]";
            ev.encodedValue = raw16;
            rc = ec_.writeEcRamByte(4, 0x04, spec.selectorOrCmd);
            if (rc == 0) rc = ec_.writeEcRamByte(4, 0x09, static_cast<std::uint8_t>((raw16 >> 8) & 0xffu));
            if (rc == 0) rc = ec_.writeEcRamByte(4, 0x0a, static_cast<std::uint8_t>(raw16 & 0xffu));
            if (rc == 0) rc = ec_.writeEcRamByte(4, 0x03, 0x02);
            break;
        }
        }

        ev.error = rc;
        result.fieldEvents.push_back(ev);
        if (rc != 0 && mode_ == R8AmdExecMode::SafeHardwareWrite) {
            result.error = rc;
            result.detail = std::string("EC/SMBus write failed on ") + spec.control;
            return result;
        }
    }

    const int enableRc = executeTr5Bank2Enable(ec_, request.enableChecked, mode_,
                                               result.enable5cAfter, result.enable5dAfter);
    if (enableRc != 0 && mode_ == R8AmdExecMode::SafeHardwareWrite) {
        result.error = enableRc;
        result.detail = "EC bank 2 Enable RMW failed";
        return result;
    }

    result.appliedModalShown = true;
    result.refreshCalled = true;
    result.detail = "tr5_mb2 first Apply completed";
    return result;
}

R8Tr5Mb2SecondResult R8Tr5Mb2Controller::applySecond(const std::string &vcore0LlText,
                                                     const std::string &vcore1LlText) {
    R8Tr5Mb2SecondResult result;
    result.addresses = loadlineAddresses();

    const std::string *texts[2] = {&vcore0LlText, &vcore1LlText};
    const char *controls[2] = {"lineEdit_8", "lineEdit_13"};
    const char *labels[2] = {"VCore0 LL", "VCore1 LL"};
    unsigned levels[2] = {0, 0};

    // Pass 1 (SafeHardwareWrite): strict validation of loadline level [1..8].
    for (std::size_t ch = 0; ch < 2u; ++ch) {
        if (texts[ch]->empty()) continue;
        if (mode_ == R8AmdExecMode::SafeHardwareWrite) {
            if (!parseStrictLoadlineLevel(*texts[ch], levels[ch])) {
                result.error = -EINVAL;
                result.detail = std::string("Invalid loadline level (expected 1..8) in ") + controls[ch];
                return result;
            }
        } else {
            levels[ch] = boardQtLoadlineLevel(*texts[ch]);
        }
    }

    R8AmdEcSmbusClient smb(ec_, clock_, mode_);

    for (std::size_t ch = 0; ch < 2u; ++ch) {
        if (texts[ch]->empty()) continue;
        const std::uint8_t addr = result.addresses[ch];
        const std::uint16_t word = r8Tr5LoadlineWordCswtch283(levels[ch]);
        R8Tr5FieldEvent ev;
        ev.control = controls[ch];
        ev.label = labels[ch];
        ev.target = "vrm192c(" + hexU32(addr, 2) + ")[p0,0x28]";
        ev.encodedValue = word;

        int resumeErr = 0;
        int rc = 0;
        {
            R8EcArbitrationGuard guard(&ec_, &resumeErr);
            rc = guard.acquireError();
            if (rc == 0) rc = smb.writeByte(addr, 0x00, 0x00);
            if (rc == 0) rc = smb.writeWord(addr, 0x28, word);
        }
        ev.error = rc ? rc : resumeErr;
        result.fieldEvents.push_back(ev);

        if (resumeErr != 0 && result.resumeError == 0) result.resumeError = resumeErr;
        if ((rc != 0 || resumeErr != 0) && mode_ == R8AmdExecMode::SafeHardwareWrite) {
            result.error = rc ? rc : resumeErr;
            result.detail = (rc != 0) ? (std::string("VRM loadline write failed on ") + controls[ch])
                                      : "EC arbitration startEc() failed after loadline write";
            return result;
        }
    }

    result.appliedModalShown = true;
    result.refreshCalled = true;
    result.detail = "tr5_mb2 second Apply completed";
    return result;
}

// ===========================================================================
// 5. WRX90E rw_ecram Write UI Controller
// ===========================================================================
R8RwEcramController::R8RwEcramController(R8EcTransport &ec, R8AmdExecMode mode, std::uint8_t maxBank)
    : ec_(ec), mode_(mode), maxBank_(maxBank) {}

R8RwEcramWriteResult R8RwEcramController::clickWrite(const std::string &offsetHexText,
                                                     const std::string &valueHexText,
                                                     const std::string &bankHexText,
                                                     bool explicitWriteAuthorized) {
    R8RwEcramWriteResult res;
    res.immediateRefreshCalled = false;

    // 1. Short-circuit empty check in strict widget order: Offset -> Value -> Bank.
    if (offsetHexText.empty()) res.emptyShortCircuitWidget = "lineEdit";
    else if (valueHexText.empty()) res.emptyShortCircuitWidget = "lineEdit_2";
    else if (bankHexText.empty()) res.emptyShortCircuitWidget = "lineEdit_3";

    if (!res.emptyShortCircuitWidget.empty()) {
        res.modalTitle = "Error";
        res.modalText = "Nothing to Write!";
        res.modalIsWarning = true;
        res.detail = "Empty input short-circuit on " + res.emptyShortCircuitWidget;
        res.stateAfter = state_;
        return res;
    }

    // 2. Parse hex fields.
    if (mode_ == R8AmdExecMode::SafeHardwareWrite) {
        if (!explicitWriteAuthorized) {
            res.error = -EACCES;
            res.modalTitle = "Error";
            res.modalText = "Raw EC RAM write requires explicit authorization";
            res.modalIsWarning = true;
            res.detail = "Write denied: explicit authorization gate not set";
            res.stateAfter = state_;
            return res;
        }
        const bool offValid = parseStrictHexByte(offsetHexText, res.wireOffset, res.parsedOffsetU32, res.offsetHexOk);
        const bool valValid = parseStrictHexByte(valueHexText, res.wireValue, res.parsedValueU32, res.valueHexOk);
        const bool bankValid = parseStrictHexByte(bankHexText, res.wireBank, res.parsedBankU32, res.bankHexOk);
        if (!offValid || !valValid || !bankValid || res.wireBank > maxBank_) {
            res.error = -EINVAL;
            res.modalTitle = "Error";
            res.modalText = "Invalid hex byte (expected 0x00..0xFF) or bank out of range";
            res.modalIsWarning = true;
            res.detail = "Safe-mode hex validation rejected input with 0 EC writes";
            res.stateAfter = state_;
            return res;
        }
    } else {
        // FaithfulElfReplay: toUInt(&ok, 16) ignoring ok + silent uint8 truncation.
        res.parsedOffsetU32 = parseQtHexUInt32(offsetHexText, res.offsetHexOk);
        res.parsedValueU32 = parseQtHexUInt32(valueHexText, res.valueHexOk);
        res.parsedBankU32 = parseQtHexUInt32(bankHexText, res.bankHexOk);
        res.wireOffset = static_cast<std::uint8_t>(res.parsedOffsetU32 & 0xffu);
        res.wireValue = static_cast<std::uint8_t>(res.parsedValueU32 & 0xffu);
        res.wireBank = static_cast<std::uint8_t>(res.parsedBankU32 & 0xffu);
    }

    // 3. Disconnect timer before write.
    state_.timerConnected = false;
    res.timerDisconnected = true;

    // 4. Write EC RAM byte.
    const int rc = ec_.writeEcRamByte(res.wireBank, res.wireOffset, res.wireValue);
    res.ecWriteIssued = true;

    if (mode_ == R8AmdExecMode::SafeHardwareWrite) {
        // Always reconnect & restart timer cleanly even on write failure.
        state_.timerConnected = true;
        state_.timerRunning = true;
        state_.timerIntervalMs = 2000u;
        res.timerReconnected = true;
        res.timerRestartedMs = 2000u;

        if (rc != 0) {
            res.error = rc;
            res.modalTitle = "Error";
            res.modalText = "EC RAM write failed";
            res.modalIsWarning = true;
            res.detail = "Bounded EC::Wr_ECRAM failed; cached_bank and first_value_armed preserved";
            res.stateAfter = state_;
            return res;
        }
        state_.offsetU32 = res.parsedOffsetU32;
        state_.cachedBank = static_cast<std::int32_t>(res.wireBank);
        state_.firstValueArmed = false; // Safe-mode: do NOT arm lineEdit_2 clobber quirk!
        res.modalTitle = "Write";
        res.modalText = "Applied!";
        res.modalIsWarning = false;
        res.detail = "Safe-mode EC RAM write completed with cached_bank synced";
        res.stateAfter = state_;
        return res;
    }

    // FaithfulElfReplay: exact 0x6b6be0 post-write mutations (cached_bank NOT updated,
    // first_value_armed re-set to 1, unconditional "Applied!", reconnect + start(2000)).
    state_.offsetU32 = res.parsedOffsetU32;
    state_.firstValueArmed = true;
    res.modalTitle = "Write";
    res.modalText = "Applied!";
    res.modalIsWarning = false;
    state_.timerConnected = true;
    state_.timerRunning = true;
    state_.timerIntervalMs = 2000u;
    res.timerReconnected = true;
    res.timerRestartedMs = 2000u;
    res.detail = (rc == 0)
        ? "Faithful Linux R8 rw_ecram Write completed (first_value_armed re-armed)"
        : "Faithful Linux R8 rw_ecram Write ignored EC error and showed Applied!";
    res.stateAfter = state_;
    return res;
}

bool R8RwEcramController::simulateRefreshTick(std::uint8_t cell00Value, std::string &lineEdit2TextOut) {
    if (!state_.timerConnected || !state_.timerRunning) return false;
    if (!state_.firstValueArmed) return false;
    static const char digits[] = "0123456789abcdef";
    std::string hex;
    if (cell00Value >= 0x10u) hex += digits[cell00Value >> 4];
    hex += digits[cell00Value & 0xfu];
    lineEdit2TextOut = hex;
    state_.firstValueArmed = false;
    return true;
}

// ===========================================================================
// 6. WRX90E mbec-1405/* Firmware-Open Diagnostic Records
// ===========================================================================
const std::vector<R8Mbec1405BoundaryRecord> &r8Wrx90Mbec1405Boundaries() {
    static const std::vector<R8Mbec1405BoundaryRecord> kRecords = []() {
        auto make = [](const char *id, const char *title, const char *ev, const char *reason) {
            R8Mbec1405BoundaryRecord r;
            r.gapId = id;
            r.title = title;
            r.verifiedStaticEvidence = ev;
            r.openBoundaryReason = reason;
            return r;
        };
        std::vector<R8Mbec1405BoundaryRecord> v;
        v.push_back(make(
            "mbec-1405/callers",
            "MBEC-X690-0139 normal callers of CODE 0xB3FE / 0xB7A0 / 0xD01D",
            "R4-R7 traced normal slot-5 path bank-3 low-byte handler -> 0xA722 -> 0x2033 (<=8 raw counts/step from 0xFDED toward 0x1052, bounded by 0xF7AE/0xF78E). CODE 0xB3FE, 0xB7A0, 0xD01D are valid adjust/Timer0-borrow routines.",
            "No normal runtime caller reaching 0xB3FE/0xB7A0/0xD01D was proven statically; new Linux ELF adds zero MBEC/1405 evidence (label_35 remains constant '2400'); external ASUS 1405 capsule / MBEC-X690-0139 is absent."));
        v.push_back(make(
            "mbec-1405/pin",
            "MBEC-X690-0139 selector 0x25 physical package pin / board net / electrical unit",
            "Fallback GPIO table (CODE 0xE16B) and runtime view resolve selector 0x25 to bit 5 of byte 4 (XDATA offsets ending in 0x04).",
            "MCU package pin number, board net routing, and electrical conversion (PWM duty vs DAC code, physical V/mV or deg C) require schematic or live hardware measurement."));
        v.push_back(make(
            "mbec-1405/selector",
            "MBEC-X690-0139 normal slot-5 caller of second-page selector 0x9D79",
            "Bank 7 0x5C20 / scheduled state 0x84BE / 0x8603 feed slot-5 setter via index 0x24 (0xF8A5.4 / 0xF8EE); second-page selector 0x9D79 exists in CODE.",
            "Normal slot-5 runtime caller reaching second-page selector 0x9D79 remains unproven; external ASUS 1405 binary is absent."));
        v.push_back(make(
            "mbec-1405/timer",
            "MBEC-X690-0139 Timer0 input clock, divider, and elapsed wall-clock service interval",
            "Startup (0xD154, 0xE034) loads 16-bit Timer0 with 0xF63B (2501 counter ticks to overflow), TMOD=0x01, TCON=0x10, IE=0x82.",
            "Input oscillator frequency (Hz), prescaler/divider ratio, and wall-clock period (ms/us) are absent from both Linux ELF and firmware image without MCU datasheet or live probe."));
        return v;
    }();
    return kRecords;
}

// ===========================================================================
// 7. TRX50 Fallback Panel Controller (tr5_mb)
// ===========================================================================
std::uint16_t r8EncodeTr5AuxOffsetWord(double offsetMv, R8AmdExecMode mode) {
    const double scaled = offsetMv / 3.90625;
    const std::int32_t raw32 = truncateDoubleToInt32(scaled);
    if (mode == R8AmdExecMode::SafeHardwareWrite) {
        std::int32_t clamped = raw32;
        if (clamped < -32768) clamped = -32768;
        if (clamped > 32767) clamped = 32767;
        return static_cast<std::uint16_t>(static_cast<std::int16_t>(clamped));
    }
    // FaithfulElfReplay: exact vrm1928::wr_offset2 (0x23d470) / vrm1929::wr_offset (0x3d5870)
    // log2 XOR+1 negative conversion loop.
    if (!(0.0 > scaled)) return static_cast<std::uint16_t>(raw32 & 0xffff);
    const std::uint16_t low16 = static_cast<std::uint16_t>(raw32 & 0xffff);
    if (low16 == 0u) return 0u;
    const int bits = truncateDoubleToInt32(std::log2(static_cast<double>(low16)) + 1.0);
    if (bits <= 0) return static_cast<std::uint16_t>((raw32 + 1) & 0xffff);
    std::uint32_t val = static_cast<std::uint32_t>(raw32);
    for (int c = 0; c < bits && c < 31; ++c) {
        val ^= (1u << static_cast<unsigned>(c));
    }
    val += 1u;
    return static_cast<std::uint16_t>(val & 0xffffu);
}

R8Tr5MbFallbackController::R8Tr5MbFallbackController(R8EcTransport &ec,
                                                     R8SmbusI2cTransport &fchSmb,
                                                     R8LowLevelBus &bus,
                                                     const R8Tr5MbFallbackConfig &config)
    : ec_(ec), fchSmb_(fchSmb), bus_(bus), config_(config) {}

int R8Tr5MbFallbackController::writeVrm192cVoltage(std::uint8_t addr, std::uint8_t page,
                                                   std::uint32_t mv, int &resumeErr) {
    R8AmdEcSmbusClient smb(ec_, bus_.clock(), config_.mode);
    R8EcArbitrationGuard guard(&ec_, &resumeErr);
    int rc = guard.acquireError();
    if (rc != 0) return rc;

    // vrm192c::wr_vcore (0x3d7d90) and wr_vcore2 (0x3d6080) issue 3 mandatory
    // wr_32bit_addr_block (vtable +0x2e8 -> 0x43bf50) unlock/config writes:
    // Wr_ECSMB_Byte(addr, 0, page) + Wr_ECSMB_Block(addr, 0xce, 4B_le_reg)
    // + Wr_ECSMB_Block(addr, 0xde, 4B_le_val) before writing 0xcd.
    struct Vrm192cCfgWrite {
        std::uint32_t regAddr;
        std::uint32_t regVal;
    };
    static const Vrm192cCfgWrite kCfgWrites[3] = {
        {0x2005dd30u, 0x01041303u},
        {0x70005004u, 0x00000003u},
        {0x70005404u, 0x00000003u}
    };
    for (std::size_t i = 0; i < 3u; ++i) {
        rc = smb.writeByte(addr, 0x00, page);
        if (rc != 0) return rc;
        const std::uint32_t ra = kCfgWrites[i].regAddr;
        const std::uint32_t rv = kCfgWrites[i].regVal;
        const std::uint8_t addrBuf[4] = {
            static_cast<std::uint8_t>(ra & 0xffu),
            static_cast<std::uint8_t>((ra >> 8) & 0xffu),
            static_cast<std::uint8_t>((ra >> 16) & 0xffu),
            static_cast<std::uint8_t>((ra >> 24) & 0xffu)
        };
        const std::uint8_t valBuf[4] = {
            static_cast<std::uint8_t>(rv & 0xffu),
            static_cast<std::uint8_t>((rv >> 8) & 0xffu),
            static_cast<std::uint8_t>((rv >> 16) & 0xffu),
            static_cast<std::uint8_t>((rv >> 24) & 0xffu)
        };
        rc = smb.writeBlock(addr, 0xce, addrBuf, 4u);
        if (rc != 0) return rc;
        rc = smb.writeBlock(addr, 0xde, valBuf, 4u);
        if (rc != 0) return rc;
    }

    rc = smb.writeByte(addr, 0x00, page);
    if (rc != 0) return rc;
    std::uint32_t packed = 0x00000001u;
    if (mv != 0u) {
        const std::int32_t diff = static_cast<std::int32_t>(mv) - 245;
        const std::uint32_t code = (static_cast<std::uint32_t>(diff / 5) & 0xfffu) | 0x2000u;
        packed = (code << 16) | 1u;
    }
    const std::uint8_t payload[4] = {
        static_cast<std::uint8_t>(packed & 0xffu),
        static_cast<std::uint8_t>((packed >> 8) & 0xffu),
        static_cast<std::uint8_t>((packed >> 16) & 0xffu),
        static_cast<std::uint8_t>((packed >> 24) & 0xffu)
    };
    const std::uint8_t zeros[4] = {0, 0, 0, 0};
    rc = smb.writeBlock(addr, 0xcd, payload, 4u);
    if (rc != 0) return rc;
    return smb.writeBlock(addr, 0xcd, zeros, 4u);
}

int R8Tr5MbFallbackController::writeVrm192cOffset(std::uint8_t addr, std::uint8_t page,
                                                  std::int32_t mv, int &resumeErr) {
    R8AmdEcSmbusClient smb(ec_, bus_.clock(), config_.mode);
    R8EcArbitrationGuard guard(&ec_, &resumeErr);
    int rc = guard.acquireError();
    if (rc != 0) return rc;
    rc = smb.writeByte(addr, 0x00, page);
    if (rc != 0) return rc;
    const std::int32_t steps = truncateDoubleToInt32(static_cast<double>(mv) / 5.0);
    const std::uint32_t code = (static_cast<std::uint32_t>(steps) & 0xfffu) | 0x3000u;
    const std::uint32_t packed = (code << 16) | 1u;
    const std::uint8_t payload[4] = {
        static_cast<std::uint8_t>(packed & 0xffu),
        static_cast<std::uint8_t>((packed >> 8) & 0xffu),
        static_cast<std::uint8_t>((packed >> 16) & 0xffu),
        static_cast<std::uint8_t>((packed >> 24) & 0xffu)
    };
    const std::uint8_t zeros[4] = {0, 0, 0, 0};
    rc = smb.writeBlock(addr, 0xcd, payload, 4u);
    if (rc != 0) return rc;
    return smb.writeBlock(addr, 0xcd, zeros, 4u);
}

int R8Tr5MbFallbackController::writeVrm192cWord(std::uint8_t addr, std::uint8_t page,
                                                std::uint8_t reg, std::uint16_t word, int &resumeErr) {
    R8AmdEcSmbusClient smb(ec_, bus_.clock(), config_.mode);
    R8EcArbitrationGuard guard(&ec_, &resumeErr);
    int rc = guard.acquireError();
    if (rc != 0) return rc;
    rc = smb.writeByte(addr, 0x00, page);
    if (rc != 0) return rc;
    return smb.writeWord(addr, reg, word);
}

int R8Tr5MbFallbackController::writeVrm1929Word(std::uint8_t page, std::uint8_t reg,
                                                std::uint16_t word, int &resumeErr) {
    return writeVrm192cWord(0x6cu, page, reg, word, resumeErr);
}

int R8Tr5MbFallbackController::writeVrm1928Word(std::uint8_t page, std::uint8_t reg, std::uint16_t word) {
    int rc = fchSmb_.writeByte(0x40u, 0x00u, page);
    if (rc != 0 && config_.mode == R8AmdExecMode::SafeHardwareWrite) return rc;
    rc = fchSmb_.writeWord(0x40u, reg, word);
    if (rc != 0 && config_.mode == R8AmdExecMode::SafeHardwareWrite) return rc;
    return 0;
}

int R8Tr5MbFallbackController::fchMiscRead32(std::uint64_t offset, std::uint32_t &out) {
    out = 0;
    std::uint64_t raw = 0;
    const int rc = r8MmioRead(bus_, config_.fchMiscBase, offset, 4, raw);
    if (rc != 0) return rc;
    out = static_cast<std::uint32_t>(raw & 0xffffffffu);
    return 0;
}

int R8Tr5MbFallbackController::fchMiscRmw32(std::uint64_t offset, unsigned bit, std::uint32_t mask,
                                            std::uint32_t fieldVal, std::uint32_t &afterOut) {
    std::uint32_t cur = 0;
    int rc = fchMiscRead32(offset, cur);
    if (rc != 0) return rc;
    const std::uint32_t next = (cur & ~(mask << bit)) | ((fieldVal & mask) << bit);
    rc = r8MmioWrite(bus_, config_.fchMiscBase, offset, 4, next);
    if (rc != 0) return rc;
    afterOut = next;
    // CG1_cfg_update_req(): RMW FCH MISC offset 0x40 bit 30 = 1.
    std::uint32_t r40 = 0;
    rc = fchMiscRead32(0x40u, r40);
    if (rc != 0) return rc;
    return r8MmioWrite(bus_, config_.fchMiscBase, 0x40u, 4, r40 | (1u << 30));
}

int R8Tr5MbFallbackController::smnRead32(std::uint32_t smnAddr, std::uint32_t &out) {
    out = 0;
    int rc = bus_.pciWrite(0, 0, 0, 0xf8, 4, smnAddr);
    if (rc != 0) return rc;
    rc = bus_.clock().delayUs(20000u);
    if (rc != 0) return rc;
    return bus_.pciRead(0, 0, 0, 0xfc, 4, out);
}

int R8Tr5MbFallbackController::smnWrite32(std::uint32_t smnAddr, std::uint32_t value) {
    int rc = bus_.pciWrite(0, 0, 0, 0xf8, 4, smnAddr);
    if (rc != 0) return rc;
    rc = bus_.clock().delayUs(20000u);
    if (rc != 0) return rc;
    return bus_.pciWrite(0, 0, 0, 0xfc, 4, value);
}

R8Tr5MbFirstResult R8Tr5MbFallbackController::applyFirst(const R8Tr5MbFirstRequest &request) {
    R8Tr5MbFirstResult result;
    result.primaryAddr = primaryAddress();
    result.secondaryAddr = secondaryAddress();

    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) {
        result.error = amdRc;
        result.detail = "AMD-only tr5_mb first Apply refused on non-AMD host";
        return result;
    }

    enum class RailKind {
        Vcore0, Vsoc, Vddio, Vcore1, McVolt, Pll18, C1v0, Tmc,
        OffCore0, OffSoc, OffMisc, OffCore1
    };
    struct Spec {
        const char *control;
        const char *label;
        RailKind kind;
        bool isSigned;
        const char *replayBlocker;
        const char *safeBlocker;
    };
    // Exact evaluation order (0,1,2,4,5,3,6,7,8,9,10,11) of tr5_mb::on_pushButton_clicked (0x9e8770).
    static const Spec kSpecs[12] = {
        {"lineEdit",    "Vcore0",       RailKind::Vcore0,   false, nullptr,      nullptr},
        {"lineEdit_2",  "VSOC",         RailKind::Vsoc,     false, nullptr,      nullptr},
        {"lineEdit_3",  "VDDIO",        RailKind::Vddio,    false, nullptr,      nullptr},
        {"lineEdit_5",  "Vcore1",       RailKind::Vcore1,   false, nullptr,      nullptr},
        {"lineEdit_7",  "MC Volt",      RailKind::McVolt,   false, nullptr,      nullptr},
        {"lineEdit_4",  "1.8VPLL",      RailKind::Pll18,    false, nullptr,      nullptr},
        {"lineEdit_12", "C1V0",         RailKind::C1v0,     false, nullptr,      nullptr},
        {"lineEdit_17", "TMC",          RailKind::Tmc,      false, nullptr,      nullptr},
        {"lineEdit_20", "Core0 Offset", RailKind::OffCore0, true,  "lineEdit",   "lineEdit"},
        {"lineEdit_21", "Soc Offset",   RailKind::OffSoc,   true,  "lineEdit_2", "lineEdit_2"},
        {"lineEdit_22", "Misc Offset",  RailKind::OffMisc,  true,  "lineEdit_2", "lineEdit_3"},
        {"lineEdit_23", "Core1 Offset", RailKind::OffCore1, true,  "lineEdit_2", "lineEdit_5"}
    };

    // Pass 1 (SafeHardwareWrite): strict validation before any write.
    if (config_.mode == R8AmdExecMode::SafeHardwareWrite) {
        for (std::size_t i = 0; i < 12u; ++i) {
            const std::string text = lookupEdit(request.edits, kSpecs[i].control);
            if (text.empty()) continue;
            if (kSpecs[i].safeBlocker && !lookupEdit(request.edits, kSpecs[i].safeBlocker).empty()) continue;
            if (kSpecs[i].isSigned) {
                std::int32_t sv = 0;
                if (!parseStrictInt32(text, sv)) {
                    result.error = -EINVAL;
                    result.detail = std::string("Invalid signed integer in ") + kSpecs[i].control;
                    return result;
                }
                const bool usesAux390625 = config_.probe6c &&
                    (kSpecs[i].kind == RailKind::OffSoc || kSpecs[i].kind == RailKind::OffMisc);
                if (usesAux390625) {
                    const double scaled = static_cast<double>(sv) / 3.90625;
                    if (scaled < -32768.0 || scaled > 32767.0) {
                        result.error = -EINVAL;
                        result.detail = std::string("Signed aux offset out of 16-bit step range in ") +
                                        kSpecs[i].control;
                        return result;
                    }
                } else {
                    // vrm192c::wr_offset / wr_offset2 masks 12-bit signed steps ([-2048..2047] * 5 mV).
                    if (sv < -10240 || sv > 10235) {
                        result.error = -EINVAL;
                        result.detail = std::string("vrm192c signed offset out of 12-bit range [-10240..10235] mV in ") +
                                        kSpecs[i].control;
                        return result;
                    }
                }
            } else {
                std::uint32_t uv = 0;
                if (!parseStrictUInt32(text, uv)) {
                    result.error = -EINVAL;
                    result.detail = std::string("Invalid unsigned integer in ") + kSpecs[i].control;
                    return result;
                }
                if ((kSpecs[i].kind == RailKind::Vcore0 || kSpecs[i].kind == RailKind::Vcore1 ||
                     (!config_.probe6c && (kSpecs[i].kind == RailKind::Vsoc || kSpecs[i].kind == RailKind::Vddio))) &&
                    uv != 0u && (uv < 245u || ((uv - 245u) / 5u) > 0xfffu)) {
                    result.error = -EINVAL;
                    result.detail = std::string("vrm192c voltage out of valid mV range in ") + kSpecs[i].control;
                    return result;
                }
                if ((kSpecs[i].kind == RailKind::McVolt ||
                     (config_.probe6c && (kSpecs[i].kind == RailKind::Vsoc || kSpecs[i].kind == RailKind::Vddio))) &&
                    (static_cast<double>(uv) / 3.90625) > 65535.0) {
                    result.error = -EINVAL;
                    result.detail = std::string("3.90625 mV rail exceeds 16-bit range in ") + kSpecs[i].control;
                    return result;
                }
                if (kSpecs[i].kind == RailKind::Tmc && (static_cast<double>(uv) / 6.25) > 65535.0) {
                    result.error = -EINVAL;
                    result.detail = "TMC exceeds 16-bit encoded range";
                    return result;
                }
                if (kSpecs[i].kind == RailKind::Pll18) {
                    std::uint8_t tmp = 0;
                    if (encodeTr5SignMagRail(uv, 1800u, 10u, config_.mode, tmp) != 0) {
                        result.error = -EINVAL;
                        result.detail = "1.8VPLL out of 7-bit sign-magnitude range";
                        return result;
                    }
                }
                if (kSpecs[i].kind == RailKind::C1v0) {
                    std::uint8_t tmp = 0;
                    if (encodeTr5SignMagRail(uv, 1000u, 5u, config_.mode, tmp) != 0) {
                        result.error = -EINVAL;
                        result.detail = "C1V0 out of 7-bit sign-magnitude range";
                        return result;
                    }
                }
            }
        }
    }

    R8AmdEcSmbusClient smb(ec_, bus_.clock(), config_.mode);

    for (std::size_t i = 0; i < 12u; ++i) {
        const Spec &sp = kSpecs[i];
        const std::string text = lookupEdit(request.edits, sp.control);
        if (text.empty()) continue;

        const char *blocker = (config_.mode == R8AmdExecMode::SafeHardwareWrite)
            ? sp.safeBlocker : sp.replayBlocker;
        R8Tr5FieldEvent ev;
        ev.control = sp.control;
        ev.label = sp.label;

        if (blocker && !lookupEdit(request.edits, blocker).empty()) {
            ev.blocked = true;
            ev.blocker = blocker;
            result.fieldEvents.push_back(ev);
            continue;
        }

        int rc = 0;
        int resumeErr = 0;
        const std::uint32_t u = static_cast<std::uint32_t>(boardQtEditNumber(text, false));
        const std::int32_t sv = static_cast<std::int32_t>(boardQtEditNumber(text, true));

        switch (sp.kind) {
        case RailKind::Vcore0:
            ev.target = "primary vrm192c(" + hexU32(result.primaryAddr, 2) + ")::wr_vcore";
            ev.encodedValue = u;
            rc = writeVrm192cVoltage(result.primaryAddr, 0, u, resumeErr);
            break;
        case RailKind::Vsoc:
            if (!config_.probe6c) {
                ev.target = "primary vrm192c(" + hexU32(result.primaryAddr, 2) + ")::wr_vcore2";
                ev.encodedValue = u;
                rc = writeVrm192cVoltage(result.primaryAddr, 1, u, resumeErr);
            } else {
                const std::uint16_t raw = static_cast<std::uint16_t>(
                    truncateDoubleToInt32(static_cast<double>(static_cast<std::int32_t>(u)) / 3.90625) & 0xffff);
                ev.target = "vrm1928(0x40)[p0,0x21]";
                ev.encodedValue = raw;
                rc = writeVrm1928Word(0, 0x21, raw);
            }
            break;
        case RailKind::Vddio:
            if (!config_.probe6c) {
                ev.target = "secondary vrm192c(" + hexU32(result.secondaryAddr, 2) + ")::wr_vcore2";
                ev.encodedValue = u;
                rc = writeVrm192cVoltage(result.secondaryAddr, 1, u, resumeErr);
            } else {
                const std::uint16_t raw = static_cast<std::uint16_t>(
                    truncateDoubleToInt32(static_cast<double>(static_cast<std::int32_t>(u)) / 3.90625) & 0xffff);
                ev.target = "third vrm1929(0x6c)[p0,0x21]";
                ev.encodedValue = raw;
                rc = writeVrm1929Word(0, 0x21, raw, resumeErr);
            }
            break;
        case RailKind::Vcore1:
            ev.target = "secondary vrm192c(" + hexU32(result.secondaryAddr, 2) + ")::wr_vcore";
            ev.encodedValue = u;
            rc = writeVrm192cVoltage(result.secondaryAddr, 0, u, resumeErr);
            break;
        case RailKind::McVolt: {
            const std::uint16_t raw = static_cast<std::uint16_t>(
                truncateDoubleToInt32(static_cast<double>(static_cast<std::int32_t>(u)) / 3.90625) & 0xffff);
            ev.target = "vrm1928(0x40)[p1,0x21]";
            ev.encodedValue = raw;
            rc = writeVrm1928Word(1, 0x21, raw);
            break;
        }
        case RailKind::Pll18: {
            std::uint8_t b = 0;
            rc = encodeTr5SignMagRail(u, 1800u, 10u, config_.mode, b);
            ev.target = "EC[0,0x28]=0 + ECSMB[0x22,0x02]";
            ev.encodedValue = b;
            if (rc == 0) rc = ec_.writeEcRamByte(0, 0x28, 0x00);
            if (rc == 0) rc = smb.writeByte(0x22, 0x02, b);
            break;
        }
        case RailKind::C1v0: {
            std::uint8_t b = 0;
            rc = encodeTr5SignMagRail(u, 1000u, 5u, config_.mode, b);
            ev.target = "ECSMB[0x22,0x01]";
            ev.encodedValue = b;
            if (rc == 0) rc = smb.writeByte(0x22, 0x01, b);
            break;
        }
        case RailKind::Tmc: {
            const std::uint16_t raw = static_cast<std::uint16_t>(
                truncateDoubleToInt32(static_cast<double>(static_cast<std::uint64_t>(u)) / 6.25) & 0xffff);
            ev.target = "EC[bank=3 0x6e/0x6f]";
            ev.encodedValue = raw;
            rc = ec_.writeEcRamByte(3, 0x6e, static_cast<std::uint8_t>((raw >> 8) & 0xffu));
            if (rc == 0) rc = ec_.writeEcRamByte(3, 0x6f, static_cast<std::uint8_t>(raw & 0xffu));
            break;
        }
        case RailKind::OffCore0:
            ev.target = "primary vrm192c(" + hexU32(result.primaryAddr, 2) + ")::wr_offset";
            ev.encodedValue = static_cast<std::uint32_t>(sv);
            rc = writeVrm192cOffset(result.primaryAddr, 0, sv, resumeErr);
            break;
        case RailKind::OffSoc:
            if (!config_.probe6c) {
                ev.target = "primary vrm192c(" + hexU32(result.primaryAddr, 2) + ")::wr_offset2";
                ev.encodedValue = static_cast<std::uint32_t>(sv);
                rc = writeVrm192cOffset(result.primaryAddr, 1, sv, resumeErr);
            } else {
                // legacy_quirk tr5_fallback_6c_offset_write_read_methods_differ:
                // Replay writes page 1 (wr_offset2) while refresh reads page 0 (rd_offset).
                // SafeHardwareWrite aligns to page 0 and proper 16-bit 2's complement.
                const std::uint8_t page = (config_.mode == R8AmdExecMode::SafeHardwareWrite) ? 0u : 1u;
                const std::uint16_t raw = r8EncodeTr5AuxOffsetWord(static_cast<double>(sv), config_.mode);
                ev.target = (page == 1u) ? "vrm1928(0x40)[p1,0x23]" : "vrm1928(0x40)[p0,0x23]";
                ev.encodedValue = raw;
                rc = writeVrm1928Word(page, 0x23, raw);
            }
            break;
        case RailKind::OffMisc:
            if (!config_.probe6c) {
                ev.target = "secondary vrm192c(" + hexU32(result.secondaryAddr, 2) + ")::wr_offset2";
                ev.encodedValue = static_cast<std::uint32_t>(sv);
                rc = writeVrm192cOffset(result.secondaryAddr, 1, sv, resumeErr);
            } else {
                // legacy_quirk: Replay writes page 0 (wr_offset) while refresh reads page 1 (rd_offset2).
                const std::uint8_t page = (config_.mode == R8AmdExecMode::SafeHardwareWrite) ? 1u : 0u;
                const std::uint16_t raw = r8EncodeTr5AuxOffsetWord(static_cast<double>(sv), config_.mode);
                ev.target = (page == 0u) ? "third vrm1929(0x6c)[p0,0x23]" : "third vrm1929(0x6c)[p1,0x23]";
                ev.encodedValue = raw;
                rc = writeVrm1929Word(page, 0x23, raw, resumeErr);
            }
            break;
        case RailKind::OffCore1:
            ev.target = "secondary vrm192c(" + hexU32(result.secondaryAddr, 2) + ")::wr_offset";
            ev.encodedValue = static_cast<std::uint32_t>(sv);
            rc = writeVrm192cOffset(result.secondaryAddr, 0, sv, resumeErr);
            break;
        }

        if (resumeErr != 0 && result.resumeError == 0) result.resumeError = resumeErr;
        ev.error = rc ? rc : resumeErr;
        result.fieldEvents.push_back(ev);
        if ((rc != 0 || resumeErr != 0) && config_.mode == R8AmdExecMode::SafeHardwareWrite) {
            result.error = rc ? rc : resumeErr;
            result.detail = std::string("tr5_mb first Apply failed on ") + sp.control;
            return result;
        }
    }

    const int enableRc = executeTr5Bank2Enable(ec_, request.enableChecked, config_.mode,
                                               result.enable5cAfter, result.enable5dAfter);
    if (enableRc != 0 && config_.mode == R8AmdExecMode::SafeHardwareWrite) {
        result.error = enableRc;
        result.detail = "tr5_mb bank 2 Enable RMW failed";
        return result;
    }

    result.appliedModalShown = true;
    result.refreshCalled = true;
    result.detail = "tr5_mb first Apply completed";
    return result;
}

R8Tr5MbSecondResult R8Tr5MbFallbackController::applySecond(const R8Tr5MbSecondRequest &request) {
    R8Tr5MbSecondResult result;
    const bool safe = (config_.mode == R8AmdExecMode::SafeHardwareWrite);
    // legacy_quirk tr5_fallback_second_apply_ignores_84_90_fallback:
    // Replay constructs local vrm192c with fixed 0x88/0xa0; Safe uses probed addresses.
    result.v0AddrUsed = safe ? primaryAddress() : 0x88u;
    result.v1AddrUsed = safe ? secondaryAddress() : 0xa0u;

    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) {
        result.error = amdRc;
        result.detail = "AMD-only tr5_mb second Apply refused on non-AMD host";
        return result;
    }

    struct Spec {
        const char *control;
        const char *label;
        bool isOcp;
    };
    static const Spec kSpecs[8] = {
        {"lineEdit_8",  "VCore0 LL",  false},
        {"lineEdit_9",  "VSOC LL",    false},
        {"lineEdit_10", "VCore OCP",  true},
        {"lineEdit_11", "VSOC OCP",   true},
        {"lineEdit_13", "VCore1 LL",  false},
        {"lineEdit_14", "VCore1 OCP", true},
        {"lineEdit_15", "VDDIO LL",   false},
        {"lineEdit_18", "VDDIO OCP",  true}
    };

    // Pass 1 (SafeHardwareWrite): strict validation of all non-empty inputs before hardware I/O.
    if (safe) {
        for (std::size_t i = 0; i < 8u; ++i) {
            const std::string text = lookupEdit(request.edits, kSpecs[i].control);
            if (text.empty()) continue;
            if (!kSpecs[i].isOcp) {
                unsigned lvl = 0;
                if (!parseStrictLoadlineLevel(text, lvl)) {
                    result.error = -EINVAL;
                    result.detail = std::string("Invalid loadline level (expected 1..8) in ") + kSpecs[i].control;
                    return result;
                }
            } else {
                std::uint32_t ocp = 0;
                if (!parseStrictUInt32(text, ocp) || ocp > 0xffffu) {
                    result.error = -EINVAL;
                    result.detail = std::string("Invalid 16-bit OCP value in ") + kSpecs[i].control;
                    return result;
                }
            }
        }
    }

    for (std::size_t i = 0; i < 8u; ++i) {
        const std::string gateText = lookupEdit(request.edits, kSpecs[i].control);
        if (gateText.empty()) continue;

        // CRITICAL LEGACY BUG (tr5_fallback_vddio_ll_reads_lineEdit_13 @ 0x9e9bf2):
        // When probe_6c == 0 and lineEdit_15 is non-empty, original ELF parses lineEdit_13!
        std::string parseText = gateText;
        if (i == 6u && !config_.probe6c && !safe) {
            parseText = lookupEdit(request.edits, "lineEdit_13");
            result.legacyLineEdit15BugTriggered = true;
        }

        R8Tr5FieldEvent ev;
        ev.control = kSpecs[i].control;
        ev.label = kSpecs[i].label;
        int rc = 0;
        int resumeErr = 0;

        if (!kSpecs[i].isOcp) {
            const unsigned lvl = safe ? static_cast<unsigned>(boardQtEditNumber(parseText, false))
                                      : boardQtLoadlineLevel(parseText);
            if (i == 0u) {
                const std::uint16_t w = r8Tr5LoadlineWordCswtch283(lvl);
                ev.target = "v0(" + hexU32(result.v0AddrUsed, 2) + ")[p0,0x28]";
                ev.encodedValue = w;
                rc = writeVrm192cWord(result.v0AddrUsed, 0, 0x28, w, resumeErr);
            } else if (i == 1u) {
                if (!config_.probe6c) {
                    const std::uint16_t w = r8Tr5LoadlineWordCswtch283(lvl);
                    ev.target = "v0(" + hexU32(result.v0AddrUsed, 2) + ")[p1,0x28]";
                    ev.encodedValue = w;
                    rc = writeVrm192cWord(result.v0AddrUsed, 1, 0x28, w, resumeErr);
                } else {
                    const std::uint16_t w = r8Tr5LoadlineWordVrm1928(lvl);
                    ev.target = "vrm1928(0x40)[p1,0x28]";
                    ev.encodedValue = w;
                    rc = writeVrm1928Word(1, 0x28, w);
                }
            } else if (i == 4u) {
                const std::uint16_t w = r8Tr5LoadlineWordCswtch283(lvl);
                ev.target = "v1(" + hexU32(result.v1AddrUsed, 2) + ")[p0,0x28]";
                ev.encodedValue = w;
                rc = writeVrm192cWord(result.v1AddrUsed, 0, 0x28, w, resumeErr);
            } else { // i == 6u: lineEdit_15 VDDIO LL
                if (!config_.probe6c) {
                    const std::uint16_t w = r8Tr5LoadlineWordCswtch283(lvl);
                    ev.target = "v1(" + hexU32(result.v1AddrUsed, 2) + ")[p1,0x28]";
                    ev.encodedValue = w;
                    rc = writeVrm192cWord(result.v1AddrUsed, 1, 0x28, w, resumeErr);
                } else {
                    const std::uint16_t w = config_.vrmParentTr5LlFlag
                        ? r8Tr5LoadlineWordCswtch283(lvl)
                        : r8Tr5LoadlineWordVrm1929(lvl);
                    ev.target = "third vrm1929(0x6c)[p0,0x28]";
                    ev.encodedValue = w;
                    rc = writeVrm1929Word(0, 0x28, w, resumeErr);
                }
            }
        } else {
            const std::uint32_t u = static_cast<std::uint32_t>(boardQtEditNumber(parseText, false));
            const std::uint16_t w = static_cast<std::uint16_t>(u & 0xffffu);
            if (i == 2u) {
                ev.target = "primary(" + hexU32(primaryAddress(), 2) + ")[p0,0x46]";
                ev.encodedValue = w;
                rc = writeVrm192cWord(primaryAddress(), 0, 0x46, w, resumeErr);
            } else if (i == 3u) {
                if (!config_.probe6c) {
                    ev.target = "primary(" + hexU32(primaryAddress(), 2) + ")[p1,0x46]";
                    ev.encodedValue = w;
                    rc = writeVrm192cWord(primaryAddress(), 1, 0x46, w, resumeErr);
                } else {
                    // legacy_quirk tr5_fallback_amd_ocp_overflow_writes_zero in Replay.
                    const std::uint16_t amdW = (!safe && u >= 0x80000000u) ? 0u : w;
                    ev.target = "vrm1928(0x40)[p1,0x46]";
                    ev.encodedValue = amdW;
                    rc = writeVrm1928Word(1, 0x46, amdW);
                }
            } else if (i == 5u) {
                ev.target = "secondary(" + hexU32(secondaryAddress(), 2) + ")[p0,0x46]";
                ev.encodedValue = w;
                rc = writeVrm192cWord(secondaryAddress(), 0, 0x46, w, resumeErr);
            } else { // i == 7u: lineEdit_18 VDDIO OCP
                if (!config_.probe6c) {
                    ev.target = "secondary(" + hexU32(secondaryAddress(), 2) + ")[p1,0x46]";
                    ev.encodedValue = w;
                    rc = writeVrm192cWord(secondaryAddress(), 1, 0x46, w, resumeErr);
                } else {
                    ev.target = "third vrm1929(0x6c)[p0,0x46]";
                    ev.encodedValue = w;
                    rc = writeVrm1929Word(0, 0x46, w, resumeErr);
                }
            }
        }

        if (resumeErr != 0 && result.resumeError == 0) result.resumeError = resumeErr;
        ev.error = rc ? rc : resumeErr;
        result.fieldEvents.push_back(ev);
        if ((rc != 0 || resumeErr != 0) && safe) {
            result.error = rc ? rc : resumeErr;
            result.detail = std::string("tr5_mb second Apply failed on ") + kSpecs[i].control;
            return result;
        }
    }

    result.appliedModalShown = true;
    result.refreshCalled = true;
    result.detail = "tr5_mb second Apply completed";
    return result;
}

R8Tr5MbBclkResult R8Tr5MbFallbackController::applyBclk(const std::string &d1_5Text,
                                                       const std::string &d1_6Text) {
    R8Tr5MbBclkResult result;
    result.usedExternalClockGen = config_.probeD2;
    result.appliedModalShown = false; // pushButton_7 NEVER shows QMessageBox
    result.refreshCalled = false;     // pushButton_7 NEVER calls refresh()

    const int amdRc = r8RequireAmdCpu(bus_);
    if (amdRc != 0) {
        result.error = amdRc;
        result.detail = "AMD-only tr5_mb BCLK Apply refused on non-AMD host";
        return result;
    }

    const bool safe = (config_.mode == R8AmdExecMode::SafeHardwareWrite);
    double clk1 = 0.0;
    double clk0 = 0.0;
    if (safe) {
        if (!parseStrictDouble(d1_5Text, clk1) || clk1 <= 0.0 || clk1 > 1000.0) {
            result.error = -EINVAL;
            result.detail = "Safe-mode rejected empty/non-finite/out-of-range CLK1 (d1_5) with 0 bus writes";
            return result;
        }
        if (config_.probeD2 && !d1_6Text.empty()) {
            if (!parseStrictDouble(d1_6Text, clk0) || clk0 <= 0.0 || clk0 > 1000.0) {
                result.error = -EINVAL;
                result.detail = "Safe-mode rejected invalid CLK0 (d1_6) with 0 bus writes";
                return result;
            }
        }
    } else {
        clk1 = boardQtToDouble(d1_5Text);
        if (!d1_6Text.empty()) clk0 = boardQtToDouble(d1_6Text);
    }

    // Branch A: Internal FCH MMIO BCLK (probe_d2 == 0)
    if (!config_.probeD2) {
        int rc = fchMiscRmw32(0x08u, 0u, 1u, 0u, result.fchReg08After);
        if (rc != 0) { result.error = rc; result.detail = "FCH disable_SSC failed"; return result; }
        rc = fchMiscRmw32(0x40u, 25u, 1u, 1u, result.fchReg40After);
        if (rc != 0) { result.error = rc; result.detail = "FCH CG1_FBDIV_LoadEn failed"; return result; }

        const std::int32_t intPart = truncateDoubleToInt32(clk1);
        const int clamped = std::min(151, std::max(96, static_cast<int>(intPart)));
        const std::uint32_t idx = static_cast<std::uint32_t>((clamped - 96) ^ 4);
        rc = fchMiscRmw32(0x10u, 4u, 0x1ffu, idx, result.fchReg10After);
        if (rc != 0) { result.error = rc; result.detail = "FCH CG1PLL int override failed"; return result; }

        const double frac = clk1 - static_cast<double>(intPart);
        const std::uint32_t fcode = (frac > 0.0) ? static_cast<std::uint32_t>(truncateDoubleToInt32(frac * 16.0)) : 0u;
        rc = fchMiscRmw32(0x10u, 25u, 0xfu, fcode, result.fchReg10After);
        if (rc != 0) { result.error = rc; result.detail = "FCH CG1PLL frac override failed"; return result; }
        (void)fchMiscRead32(0x40u, result.fchReg40After);

        result.fchProgrammed = true;
        result.detail = "Internal FCH MMIO BCLK programmed (no modal, no refresh)";
        return result;
    }

    // Branch B: External Clock Generator 0xd2 + SMN Scratch0/Scratch1 + get_strap
    R8AmdEcSmbusClient smb(ec_, bus_.clock(), config_.mode);

    // 1. Pre-read rd_cg_bclk_fd1() (select page 1, read 0xe7, 0xe6, 0xe5, 0xe4, 0xf0; discard).
    int rc = smb.writeByte(0xd2u, 0xfdu, 0x01u);
    if (rc != 0 && safe) { result.error = rc; result.detail = "Clockgen FD1 pre-read select failed"; return result; }
    static const std::uint8_t kPreRegs[5] = {0xe7u, 0xe6u, 0xe5u, 0xe4u, 0xf0u};
    for (std::size_t i = 0; i < 5u; ++i) {
        std::uint8_t dummy = 0;
        rc = smb.readByte(0xd2u, kPreRegs[i], dummy);
        if (rc != 0 && safe) { result.error = rc; result.detail = "Clockgen FD1 pre-read failed"; return result; }
    }

    // 2. Write wr_cg_bclk_fd1(clk1): select page 1 + 8-byte I2C cmd at 0xf0.
    result.fd1Packet = tr5ManualClockPacket(clk1, false);
    rc = smb.writeByte(0xd2u, 0xfdu, 0x01u);
    if (rc != 0 && safe) { result.error = rc; result.detail = "Clockgen FD1 write select failed"; return result; }
    rc = smb.writeI2cCmd(0xd2u, 0xf0u, result.fd1Packet.data(), result.fd1Packet.size());
    if (rc != 0 && safe) { result.error = rc; result.detail = "Clockgen FD1 I2C write failed"; return result; }
    result.fd1Written = true;

    // 3. Read SMN Scratch0 (0x13b00068) and FCH strap (FCH_MISC[0xac][23]).
    std::uint32_t sc0 = 0;
    rc = smnRead32(0x13b00068u, sc0);
    if (rc != 0 && safe) { result.error = rc; result.detail = "SMN Rd_Scratch0 failed"; return result; }
    std::uint32_t miscAc = 0;
    rc = fchMiscRead32(0xacu, miscAc);
    if (rc != 0 && safe) { result.error = rc; result.detail = "FCH get_strap failed"; return result; }
    result.strapValue = (miscAc >> 23) & 1u;
    result.scratch0Word = sc0;

    const auto makeScratchWord = [safe](bool isScratch0, double clk) -> std::uint32_t {
        if (!safe) return tr5ManualScratchWord(isScratch0, clk);
        const std::uint32_t tag = isScratch0 ? 0x4d430000u : 0x42430000u;
        const std::int32_t c100 = truncateDoubleToInt32(clk * 100.0);
        const std::uint32_t payload16 = static_cast<std::uint32_t>(std::max(0, std::min(65535, static_cast<int>(c100))));
        return tag | payload16;
    };

    if ((sc0 >> 16) == 0x4d43u) {
        result.scratch0Word = makeScratchWord(true, clk1);
        rc = smnWrite32(0x13b00068u, result.scratch0Word);
        if (rc != 0 && safe) { result.error = rc; result.detail = "SMN Wr_Scratch0 failed"; return result; }
        result.scratch0Written = true;

        if (result.strapValue != 1u) {
            result.scratch1Word = makeScratchWord(false, clk1);
            rc = smnWrite32(0x13b0006cu, result.scratch1Word);
            if (rc != 0 && safe) { result.error = rc; result.detail = "SMN Wr_Scratch1(clk1) failed"; return result; }
            result.scratch1Written = true;
        }
    }

    // 4. Optional CLK0 (d1_6 non-empty): wr_cg_bclk_fd0(clk0) + Rd_Scratch1 + conditional Wr_Scratch1.
    if (!d1_6Text.empty()) {
        result.fd0Packet = tr5ManualClockPacket(clk0, false);
        rc = smb.writeByte(0xd2u, 0xfdu, 0x01u);
        if (rc != 0 && safe) { result.error = rc; result.detail = "Clockgen FD0 write select failed"; return result; }
        rc = smb.writeI2cCmd(0xd2u, 0xe0u, result.fd0Packet.data(), result.fd0Packet.size());
        if (rc != 0 && safe) { result.error = rc; result.detail = "Clockgen FD0 I2C write failed"; return result; }
        result.fd0Written = true;

        std::uint32_t sc1 = 0;
        rc = smnRead32(0x13b0006cu, sc1);
        if (rc != 0 && safe) { result.error = rc; result.detail = "SMN Rd_Scratch1 failed"; return result; }
        result.scratch1Word = sc1;
        if ((sc1 >> 16) == 0x4243u && result.strapValue == 1u) {
            result.scratch1Word = makeScratchWord(false, clk0);
            rc = smnWrite32(0x13b0006cu, result.scratch1Word);
            if (rc != 0 && safe) { result.error = rc; result.detail = "SMN Wr_Scratch1(clk0) failed"; return result; }
            result.scratch1Written = true;
        }
    }

    result.detail = "External clockgen 0xd2 BCLK programmed (no modal, no refresh)";
    return result;
}

// ===========================================================================
// 8. X870E Granite Ridge PM Raw Audit & Open-Boundary Records
// ===========================================================================
const std::vector<GraniteOpenBoundaryRecord> &r8GraniteXUnknownBoundaries() {
    static const std::vector<GraniteOpenBoundaryRecord> kRecords = []() {
        auto make = [](const char *id, const char *title, const char *ev, const char *reason) {
            GraniteOpenBoundaryRecord r;
            r.gapId = id;
            r.title = title;
            r.staticEvidence = ev;
            r.openBoundaryReason = reason;
            return r;
        };
        std::vector<GraniteOpenBoundaryRecord> v;
        v.push_back(make(
            "granite/mp5-commit",
            "Installed firmware version & actual MP5 commit verification",
            "SMU 0xa6 normalizes 15 Shaper bytes (0x13993) and emits 5 packets + rebuild event 0x47 to MP5 receiver (0x19bd4, 60 B).",
            "Offline captures cannot prove which BIOS/SMU/MP5 version runs on a host or whether MP5 committed a packet without live same-boot readback."));
        v.push_back(make(
            "granite/physical-core",
            "Physical CCD / fused core / OS CPU / APIC ID binding",
            "PM arrays use ascending firmware presence rank (18 x 8*N core, 12 x N target); PEI HOB 0cdfa7da and APOB 30b174f3 are separate offline inputs.",
            "Single-target 0x620105 does not identify which physical CCD is present; separate files cannot prove physical core/CCD/APIC/OS CPU binding."));
        v.push_back(make(
            "granite/runtime-calibration",
            "Cold-start MP5 0x7cac calibration source & physical units",
            "MP5 0x7cac holds BIOS 2503 image word 0x4e39e83a; SMU 0x27ed4..0x28064 proves 0xa38c model sum is independent of SVI watt sum 0xa388.",
            "Cold-start initialization source and physical units for 0x7cac, model rows (core 0, target 0/1), config mirrors (259..262, 269, target 2), and counter rates (core 4/12, target 6/8) are absent from ELF and firmware images."));
        v.push_back(make(
            "granite/upstream-reply",
            "External producer of SMU 0x37ff4 reply payload (word 294) & 0xd24c index",
            "SMU 0x37db8/0x37ff4 supplies common word 294 (0x498) alongside selector/fallback table 0xd210..0xd250 (0xd24c).",
            "External producer generating the 0x37ff4 reply payload and runtime provenance of 0xd24c index remain unresolved statically; external BIOS 2503 capsule is absent."));
        return v;
    }();
    return kRecords;
}

GranitePmRawAudit classifyGranitePmRawAudit(const std::vector<std::uint8_t> &bytes,
                                            std::uint32_t version,
                                            const AmdPmOptions &options) {
    GranitePmRawAudit out;
    out.version = version;
    out.capturedBytes = bytes.size();
    out.expectedBytes = amdPmTableSize(version);
    out.sameBootVerified = false;
    out.mp5CommitVerified = false;
    out.physicalCoreBindingVerified = false;
    out.physicalUnitVerified = false;
    out.runtimeWriteEnabled = false;
    out.hardwareAccessed = false;
    out.has620105InElf = false;
    out.has620205InElf = false;
    out.newElfGraniteLabelsAdded = false;
    out.openBoundaries = r8GraniteXUnknownBoundaries();

    if (!isGranitePm(version)) {
        out.error = -ENOTSUP;
        out.detail = "Granite Ridge PM raw audit requires exact version 0x620105 or 0x620205";
        return out;
    }
    if (options.hasBclk) {
        out.error = -ENOTSUP;
        out.detail = "BCLK scaling is not defined for Granite Ridge PM storage";
        return out;
    }
    if (bytes.size() != out.expectedBytes) {
        out.error = -EMSGSIZE;
        out.detail = "Granite Ridge PM table length does not match exact version size (1828 B or 2452 B)";
        return out;
    }

    // Reuse existing exact-version Granite decoder to cross-verify compatibility.
    const AmdPmSnapshot snap = decodeAmdPm(bytes, version, options);
    if (snap.error != 0 && snap.error != -EDOM) {
        out.error = snap.error;
        out.detail = snap.detail;
        return out;
    }

    out.targetSlots = (version == 0x620205u) ? 2u : 1u;
    out.coreSlots = out.targetSlots * 8u;

    // 1. Decode and classify all 301 common words (0..300, byte offsets 0x000..0x4b0).
    out.commonWords.reserve(301u);
    for (unsigned idx = 0; idx < 301u; ++idx) {
        const CommonMeta meta = classifyCommonWord(idx);
        GranitePmCommonAuditEntry e;
        e.index = idx;
        e.byteOffset = idx * 4u;
        e.raw = readLe32(bytes, e.byteOffset);
        e.rawHex = hexU32(e.raw);
        e.classification = meta.cls;
        e.gapId = meta.gapId;
        e.gapGroup = meta.gapGroup;
        e.name = (meta.name[0] != '\0') ? std::string(meta.name) : ("Unlabelled common word " + std::to_string(idx));
        e.smuSourceAddress = meta.smuAddr;
        e.producerKind = meta.producerKind;
        e.note = meta.note;
        e.physicalUnitVerified = false;
        e.newElfLabelPresent = false;
        e.upstreamProducerVerified = false;

        if (idx == 288u || idx == 289u) {
            e.value = static_cast<double>(e.raw);
            e.error = 0;
        } else if (idx == 295u) {
            // Word 295 is a 4-byte raw ASCII tag, never an IEEE-754 binary32 float.
            e.value = 0.0;
            e.error = 0;
        } else {
            e.error = decodeBinary32(e.raw, e.value);
            if (e.error != 0) ++out.nonFiniteWordCount;
        }

        if (meta.cls == GranitePmWordClass::CalibratedFirmwareUnit) {
            e.unit = meta.unit;
            e.calibrated = false; // Static reference only; physical calibration remains unverified!
            ++out.unitAnchoredCommonCount;
        } else {
            e.unit = "unverified";
            e.calibrated = false;
            if (meta.cls == GranitePmWordClass::TracedUncalibratedRaw) {
                ++out.tracedUncalibratedCommonCount;
                if (e.gapGroup == "granite-common-r7-raw") ++out.r7RawCommonCount;
                else if (e.gapGroup == "granite-common-known-raw") ++out.knownRawCommonCount;
            } else {
                ++out.unlabelledCommonCount;
            }
        }
        out.commonWords.push_back(std::move(e));
    }
    out.commonWordCount = static_cast<unsigned>(out.commonWords.size());

    // 2. Decode and classify all 30 array rows (18 core + 12 target/CCD).
    out.arrayRows.reserve(30u);
    for (unsigned row = 0; row < 18u; ++row) {
        const ArrayRowMeta meta = classifyCoreRow(row);
        GranitePmArrayRowAuditEntry r;
        r.isTarget = false;
        r.row = row;
        r.slotCount = out.coreSlots;
        r.firstWordIndex = amdGranitePmCoreWordOffset(out.targetSlots, row, 0u) / 4u;
        r.classification = meta.cls;
        r.gapId = meta.gapId;
        r.name = meta.name;
        r.unit = (meta.cls == GranitePmWordClass::CalibratedFirmwareUnit) ? meta.unit : "unverified";
        r.calibrated = false;
        r.physicalUnitVerified = false;
        r.newElfLabelPresent = false;
        r.mp5SourceAddress = meta.mp5Addr;
        r.producerKind = meta.producerKind;
        r.note = meta.note;
        r.slots.reserve(out.coreSlots);
        for (unsigned slot = 0; slot < out.coreSlots; ++slot) {
            GranitePmArraySlotValue sv;
            sv.slot = slot;
            sv.byteOffset = amdGranitePmCoreWordOffset(out.targetSlots, row, slot);
            sv.raw = readLe32(bytes, sv.byteOffset);
            sv.rawHex = hexU32(sv.raw);
            sv.error = decodeBinary32(sv.raw, sv.value);
            if (sv.error != 0) ++out.nonFiniteWordCount;
            r.slots.push_back(std::move(sv));
        }
        if (meta.cls == GranitePmWordClass::CalibratedFirmwareUnit) ++out.unitAnchoredArrayRowCount;
        else ++out.tracedUncalibratedArrayRowCount;
        out.arrayRows.push_back(std::move(r));
    }
    for (unsigned row = 0; row < 12u; ++row) {
        const ArrayRowMeta meta = classifyTargetRow(row);
        GranitePmArrayRowAuditEntry r;
        r.isTarget = true;
        r.row = row;
        r.slotCount = out.targetSlots;
        r.firstWordIndex = amdGranitePmTargetWordOffset(out.targetSlots, row, 0u) / 4u;
        r.classification = meta.cls;
        r.gapId = meta.gapId;
        r.name = meta.name;
        r.unit = (meta.cls == GranitePmWordClass::CalibratedFirmwareUnit) ? meta.unit : "unverified";
        r.calibrated = false;
        r.physicalUnitVerified = false;
        r.newElfLabelPresent = false;
        r.mp5SourceAddress = meta.mp5Addr;
        r.producerKind = meta.producerKind;
        r.note = meta.note;
        r.slots.reserve(out.targetSlots);
        for (unsigned slot = 0; slot < out.targetSlots; ++slot) {
            GranitePmArraySlotValue sv;
            sv.slot = slot;
            sv.byteOffset = amdGranitePmTargetWordOffset(out.targetSlots, row, slot);
            sv.raw = readLe32(bytes, sv.byteOffset);
            sv.rawHex = hexU32(sv.raw);
            sv.error = decodeBinary32(sv.raw, sv.value);
            if (sv.error != 0) ++out.nonFiniteWordCount;
            r.slots.push_back(std::move(sv));
        }
        if (meta.cls == GranitePmWordClass::CalibratedFirmwareUnit) ++out.unitAnchoredArrayRowCount;
        else ++out.tracedUncalibratedArrayRowCount;
        out.arrayRows.push_back(std::move(r));
    }
    out.arrayRowCount = static_cast<unsigned>(out.arrayRows.size());

    if (out.nonFiniteWordCount > 0u) {
        out.error = -EDOM;
        out.detail = "Granite Ridge PM raw audit decoded all 301 common words and 30 array rows; non-finite (-EDOM) raw bits preserved";
    } else {
        out.error = 0;
        out.detail = "Granite Ridge PM raw audit decoded all 301 common words (41/19/241) and 30 array rows (22/8) with strict unverified provenance flags";
    }
    return out;
}

std::string granitePmRawAuditJson(const GranitePmRawAudit &a) {
    std::string out = "{\"format\":\"octool-r8-granite-pm-raw-audit\",\"schema\":1";
    out += ",\"version\":" + jsonQuote(hexU32(a.version));
    out += ",\"captured_bytes\":" + std::to_string(a.capturedBytes);
    out += ",\"expected_bytes\":" + std::to_string(a.expectedBytes);
    out += ",\"error\":" + std::to_string(a.error);
    out += ",\"detail\":" + jsonQuote(a.detail);
    out += ",\"same_boot_verified\":false";
    out += ",\"mp5_commit_verified\":false";
    out += ",\"physical_core_binding_verified\":false";
    out += ",\"physical_unit_verified\":false";
    out += ",\"runtime_write_enabled\":false";
    out += ",\"hardware_accessed\":false";
    out += ",\"has_620105_in_elf\":false";
    out += ",\"has_620205_in_elf\":false";
    out += ",\"new_elf_granite_labels_added\":false";
    out += ",\"counts\":{\"common_words\":" + std::to_string(a.commonWordCount) +
           ",\"unit_anchored_common\":" + std::to_string(a.unitAnchoredCommonCount) +
           ",\"traced_uncalibrated_common\":" + std::to_string(a.tracedUncalibratedCommonCount) +
           ",\"r7_raw_common\":" + std::to_string(a.r7RawCommonCount) +
           ",\"known_raw_common\":" + std::to_string(a.knownRawCommonCount) +
           ",\"unlabelled_common\":" + std::to_string(a.unlabelledCommonCount) +
           ",\"array_rows\":" + std::to_string(a.arrayRowCount) +
           ",\"unit_anchored_array_rows\":" + std::to_string(a.unitAnchoredArrayRowCount) +
           ",\"traced_uncalibrated_array_rows\":" + std::to_string(a.tracedUncalibratedArrayRowCount) +
           ",\"non_finite_words\":" + std::to_string(a.nonFiniteWordCount) + "}";

    out += ",\"common_words\":[";
    for (std::size_t i = 0; i < a.commonWords.size(); ++i) {
        const GranitePmCommonAuditEntry &e = a.commonWords[i];
        if (i > 0u) out += ',';
        const bool nonFloatAscii = (e.index == 295u);
        out += "{\"index\":" + std::to_string(e.index) +
               ",\"offset\":" + jsonQuote(hexU32(e.byteOffset)) +
               ",\"raw\":" + jsonQuote(e.rawHex) +
               ",\"stored_value\":" + ((e.error != 0 || nonFloatAscii) ? "null" : jsonNumber(e.value)) +
               ",\"error\":" + std::to_string(e.error) +
               ",\"classification\":" + jsonQuote(wordClassName(e.classification)) +
               ",\"gap_id\":" + jsonQuote(e.gapId) +
               ",\"gap_group\":" + jsonQuote(e.gapGroup) +
               ",\"name\":" + jsonQuote(e.name) +
               ",\"unit\":" + jsonQuote(e.unit) +
               ",\"calibrated\":false" +
               ",\"physical_unit_verified\":false" +
               ",\"new_elf_label_present\":false";
        if (e.index == 294u) out += ",\"upstream_producer_verified\":false";
        if (nonFloatAscii) {
            std::string asciiTag;
            asciiTag.reserve(4u);
            for (unsigned b = 0; b < 4u; ++b) {
                const unsigned char ch = static_cast<unsigned char>((e.raw >> (8u * b)) & 0xffu);
                asciiTag += (ch >= 0x20u && ch <= 0x7eu) ? static_cast<char>(ch) : '.';
            }
            out += ",\"ascii_tag\":" + jsonQuote(asciiTag);
        }
        out += '}';
    }
    out += "],\"array_rows\":[";
    for (std::size_t i = 0; i < a.arrayRows.size(); ++i) {
        const GranitePmArrayRowAuditEntry &r = a.arrayRows[i];
        if (i > 0u) out += ',';
        out += "{\"kind\":" + jsonQuote(r.isTarget ? "target" : "core") +
               ",\"row\":" + std::to_string(r.row) +
               ",\"slot_count\":" + std::to_string(r.slotCount) +
               ",\"first_word_index\":" + std::to_string(r.firstWordIndex) +
               ",\"classification\":" + jsonQuote(wordClassName(r.classification)) +
               ",\"gap_id\":" + jsonQuote(r.gapId) +
               ",\"name\":" + jsonQuote(r.name) +
               ",\"unit\":" + jsonQuote(r.unit) +
               ",\"calibrated\":false" +
               ",\"physical_unit_verified\":false" +
               ",\"new_elf_label_present\":false,\"slots\":[";
        for (std::size_t j = 0; j < r.slots.size(); ++j) {
            const GranitePmArraySlotValue &sv = r.slots[j];
            if (j > 0u) out += ',';
            out += "{\"slot\":" + std::to_string(sv.slot) +
                   ",\"offset\":" + jsonQuote(hexU32(sv.byteOffset)) +
                   ",\"raw\":" + jsonQuote(sv.rawHex) +
                   ",\"stored_value\":" + (sv.error != 0 ? "null" : jsonNumber(sv.value)) +
                   ",\"error\":" + std::to_string(sv.error) + '}';
        }
        out += "]}";
    }
    out += "],\"open_boundaries\":[";
    for (std::size_t i = 0; i < a.openBoundaries.size(); ++i) {
        const GraniteOpenBoundaryRecord &b = a.openBoundaries[i];
        if (i > 0u) out += ',';
        out += "{\"gap_id\":" + jsonQuote(b.gapId) +
               ",\"title\":" + jsonQuote(b.title) +
               ",\"resolved\":false" +
               ",\"same_boot_verified\":false" +
               ",\"mp5_commit_verified\":false" +
               ",\"physical_core_binding_verified\":false" +
               ",\"physical_unit_verified\":false" +
               ",\"upstream_producer_verified\":false" +
               ",\"runtime_write_enabled\":false}";
    }
    out += "]}";
    return out;
}

// ===========================================================================
// 9. Modular Board Panel Registry Export
// ===========================================================================
PanelActionTable r8AmdGapsActions() {
    static const PanelAction kActions[] = {
        {"wrx90e", "r8-tr5-mb2-first-apply",         true,  decodeR8Tr5Mb2FirstApply},
        {"trx50",  "r8-tr5-mb2-first-apply",         true,  decodeR8Tr5Mb2FirstApply},
        {"wrx90e", "r8-tr5-mb2-second-apply",        true,  decodeR8Tr5Mb2SecondApply},
        {"trx50",  "r8-tr5-mb2-second-apply",        true,  decodeR8Tr5Mb2SecondApply},
        {"wrx90e", "r8-rw-ecram-write",              true,  decodeR8RwEcramWrite},
        {"wrx90e", "r8-mbec-1405-boundary",          false, decodeR8Mbec1405Boundary},
        {"tr5",    "r8-tr5-mb-first-apply",          true,  decodeR8Tr5MbFirstApply},
        {"trx50",  "r8-tr5-mb-first-apply",          true,  decodeR8Tr5MbFirstApply},
        {"tr5",    "r8-tr5-mb-second-apply",         true,  decodeR8Tr5MbSecondApply},
        {"trx50",  "r8-tr5-mb-second-apply",         true,  decodeR8Tr5MbSecondApply},
        {"tr5",    "r8-tr5-mb-bclk-apply",           true,  decodeR8Tr5MbBclkApply},
        {"trx50",  "r8-tr5-mb-bclk-apply",           true,  decodeR8Tr5MbBclkApply},
        {"x870e",  "r8-granite-pm-raw-audit",        false, decodeR8GranitePmRawAudit},
        {"x870e",  "r8-granite-x-unknown-boundary",  false, decodeR8GraniteXUnknownBoundary}
    };
    return {kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} }
