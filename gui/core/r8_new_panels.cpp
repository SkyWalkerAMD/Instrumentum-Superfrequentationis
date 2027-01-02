// SPDX-License-Identifier: GPL-2.0-only
#include "r8_new_panels.h"

#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace octool { namespace core {
namespace {

// Strict decimal integer parser for SafeHardwareWrite mode (no silent 0 on garbage!).
bool parseStrictInt32(const std::string &text, std::int32_t &out, bool allowSigned) {
    out = 0;
    std::size_t pos = skipBoardQtSpace(text, 0);
    if (pos >= text.size()) return false;
    bool negative = false;
    if (text[pos] == '+') {
        ++pos;
    } else if (text[pos] == '-') {
        if (!allowSigned) return false;
        negative = true;
        ++pos;
    }
    const std::size_t firstDigit = pos;
    const std::uint64_t limit = negative
        ? UINT64_C(2147483648)
        : UINT64_C(2147483647);
    std::uint64_t value = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        value = value * 10u + static_cast<std::uint64_t>(text[pos] - '0');
        if (value > limit) return false;
        ++pos;
    }
    if (pos == firstDigit) return false;
    if (skipBoardQtSpace(text, pos) != text.size()) return false;
    if (negative) {
        if (value == UINT64_C(2147483648)) {
            out = std::numeric_limits<std::int32_t>::min();
        } else {
            out = -static_cast<std::int32_t>(value);
        }
    } else {
        out = static_cast<std::int32_t>(value);
    }
    return true;
}

int clampInt(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// Reproduces Qt 5.15 QColor::lighter(factor) exact 16-bit HSV integer arithmetic.
// In Qt 5 qcolor.cpp: RGB 8-bit -> 16-bit (c * 0x0101), convert to HSV (0..65535),
// v = (factor * v) / 100; if (v > 65535) { s = max(0, s - (v - 65535)); v = 65535; }
// then convert back to 8-bit RGB (round via +0x80 >> 8 or / 257).
R8RgbColor qt5LighterColor(const R8RgbColor &in, int factor) {
    if (factor <= 0) return in;
    const double r = static_cast<double>(in.r) / 255.0;
    const double g = static_cast<double>(in.g) / 255.0;
    const double b = static_cast<double>(in.b) / 255.0;
    const double maxC = std::max(r, std::max(g, b));
    const double minC = std::min(r, std::min(g, b));
    const double delta = maxC - minC;

    double h = -1.0; // achromatic
    double s = (maxC > 0.0) ? (delta / maxC) : 0.0;
    double v = maxC;

    if (delta > 0.0) {
        if (maxC == r) {
            h = 60.0 * ((g - b) / delta);
            if (h < 0.0) h += 360.0;
        } else if (maxC == g) {
            h = 60.0 * (((b - r) / delta) + 2.0);
        } else {
            h = 60.0 * (((r - g) / delta) + 4.0);
        }
        // Qt 5.15 QColor::toHsv() quantizes hue to ushort centidegrees (0..35999).
        int h100 = static_cast<int>(std::floor(h * 100.0 + 0.5)) % 36000;
        if (h100 < 0) h100 += 36000;
        h = static_cast<double>(h100) / 100.0;
    }

    // Qt 5.15 QColor::lighter(int factor) scales 16-bit HSV value and spills overflow
    // into desaturation:
    //   v16 = (factor * v16) / 100;
    //   if (v16 > 65535) { s16 = max(0, s16 - (v16 - 65535)); v16 = 65535; }
    int s16 = static_cast<int>(std::floor(s * 65535.0 + 0.5));
    int v16 = static_cast<int>(std::floor(v * 65535.0 + 0.5));
    if (factor > 100) {
        v16 = (factor * v16) / 100;
        if (v16 > 65535) {
            s16 -= (v16 - 65535);
            if (s16 < 0) s16 = 0;
            v16 = 65535;
        }
    } else {
        v16 = (factor * v16) / 100;
    }

    const double sn = static_cast<double>(s16) / 65535.0;
    const double vn = static_cast<double>(v16) / 65535.0;

    double rr = vn;
    double gg = vn;
    double bb = vn;
    if (h >= 0.0 && sn > 0.0) {
        const double sector = h / 60.0;
        const int idx = static_cast<int>(std::floor(sector)) % 6;
        const double f = sector - std::floor(sector);
        const double p = vn * (1.0 - sn);
        const double q = vn * (1.0 - sn * f);
        const double t = vn * (1.0 - sn * (1.0 - f));
        switch (idx) {
        case 0: rr = vn; gg = t;  bb = p;  break;
        case 1: rr = q;  gg = vn; bb = p;  break;
        case 2: rr = p;  gg = vn; bb = t;  break;
        case 3: rr = p;  gg = q;  bb = vn; break;
        case 4: rr = t;  gg = p;  bb = vn; break;
        default: rr = vn; gg = p; bb = q;  break;
        }
    }

    const auto toByte = [](double c) -> std::uint8_t {
        return static_cast<std::uint8_t>(
            clampInt(static_cast<int>(std::floor(c * 255.0 + 0.5)), 0, 255));
    };
    return R8RgbColor{toByte(rr), toByte(gg), toByte(bb)};
}

std::string formatRgbHex(const R8RgbColor &c) {
    static const char kHex[] = "0123456789abcdef";
    std::string out("#000000");
    out[1] = kHex[(c.r >> 4) & 0x0f];
    out[2] = kHex[c.r & 0x0f];
    out[3] = kHex[(c.g >> 4) & 0x0f];
    out[4] = kHex[c.g & 0x0f];
    out[5] = kHex[(c.b >> 4) & 0x0f];
    out[6] = kHex[c.b & 0x0f];
    return out;
}

std::string formatByteHex(std::uint8_t b) {
    static const char kHex[] = "0123456789abcdef";
    std::string out("0x00");
    out[2] = kHex[(b >> 4) & 0x0f];
    out[3] = kHex[b & 0x0f];
    return out;
}

std::string formatWordHex(std::uint16_t w) {
    static const char kHex[] = "0123456789abcdef";
    std::string out("0x0000");
    out[2] = kHex[(w >> 12) & 0x0f];
    out[3] = kHex[(w >> 8) & 0x0f];
    out[4] = kHex[(w >> 4) & 0x0f];
    out[5] = kHex[w & 0x0f];
    return out;
}

// Lookup tables for vrm3701 loadline levels 1..7 (Section 2.5)
const std::array<std::uint16_t, 7> kVrm3701LlTable{{
    0x00aa, 0x0090, 0x0078, 0x0060, 0x0050, 0x0030, 0x0018
}};
const std::array<std::uint32_t, 7> kVrm3701LlDwordTable{{
    0x00024c3c, 0x0002b672, 0x00034155, 0x000411ab, 0x0004e200, 0x0004e200, 0x0004e200
}};
const std::array<std::uint16_t, 7> kVrm3701Ll3Table{{
    0x0136, 0x00f8, 0x00d9, 0x00ba, 0x007c, 0x005d, 0x003e
}};
const std::array<std::uint32_t, 7> kVrm3701Ll3DwordTable{{
    0x00014295, 0x0001933a, 0x0001933a, 0x0001933a, 0x0001933a, 0x0001933a, 0x0001933a
}};

int decodeVrm3701LlLevel(std::uint16_t rawWord, const std::array<std::uint16_t, 7> &tbl) {
    // Scans tbl[6..0] descending for first tbl[i] >= rawWord; returns i + 1 (default 1).
    for (int i = 6; i >= 0; --i) {
        if (tbl[static_cast<std::size_t>(i)] >= rawWord) return i + 1;
    }
    return 1;
}

// ============================================================================
// Offline Capture Decoders (board_panel_registry.h)
// ============================================================================

using capture_json::Json;
using capture_json::check;

void checkAllowedKeys(const Json &obj, std::initializer_list<const char *> allowed, const char *ctx) {
    check(obj.kind == Json::Object, ctx);
    for (const auto &kv : obj.members) {
        check(std::find(allowed.begin(), allowed.end(), kv.first) != allowed.end(), ctx);
    }
}

bool readBoolOpt(const Json &obj, const char *key, bool defVal) {
    if (!obj.has(key)) return defVal;
    const auto &v = obj.at(key);
    check(v.kind == Json::Boolean, "Expected boolean field");
    return v.text == "true";
}

std::string readStringOpt(const Json &obj, const char *key, const std::string &defVal = {}) {
    if (!obj.has(key)) return defVal;
    const auto &v = obj.at(key);
    check(v.kind == Json::String, "Expected string field");
    return v.text;
}

R8PanelPolicy readPolicyOpt(const Json &inputs, R8PanelPolicy defPolicy) {
    if (!inputs.has("policy")) return defPolicy;
    const auto p = readStringOpt(inputs, "policy");
    if (p == "safe") return R8PanelPolicy::SafeHardwareWrite;
    if (p == "replay") return R8PanelPolicy::FaithfulElfReplay;
    check(false, "Unknown R8 panel capture policy (expected 'safe' or 'replay')");
    return defPolicy;
}

// Deterministic in-memory mock transport driven by offline JSON capture state.
class CaptureEcTransport final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    int stopCalls = 0;
    int startCalls = 0;

    static std::uint16_t key(std::uint8_t bank, std::uint8_t off) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | off);
    }
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        const auto it = ram.find(key(bank, offset));
        out = (it != ram.end()) ? it->second : 0;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ram[key(bank, offset)] = value;
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t hi = 0;
        std::uint8_t lo = 0;
        readEcRamByte(bank, offset, hi);
        readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), lo);
        out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi) << 8) | lo);
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        writeEcRamByte(bank, offset, static_cast<std::uint8_t>((value >> 8) & 0xffu));
        writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), static_cast<std::uint8_t>(value & 0xffu));
        return 0;
    }
    int stopEc() override { ++stopCalls; return 0; }
    int startEc() override { ++startCalls; return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

class CaptureSmbusTransport final : public R8SmbusI2cTransport {
public:
    std::map<std::uint8_t, std::uint8_t> currentPage;
    std::map<std::uint32_t, std::uint8_t> bytes;
    std::map<std::uint32_t, std::uint16_t> words;
    std::map<std::uint32_t, std::uint32_t> dwords;

    static std::uint32_t regKey(std::uint8_t addr, std::uint8_t page, std::uint8_t cmd) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) |
               static_cast<std::uint32_t>(cmd);
    }

    std::uint8_t pageFor(std::uint8_t addr) const {
        const auto it = currentPage.find(addr);
        return (it != currentPage.end()) ? it->second : 0;
    }

    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        return R8BusProbeStatus::Hit;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        const auto itPaged = bytes.find(regKey(addr, pageFor(addr), cmd));
        if (itPaged != bytes.end()) {
            out = itPaged->second;
            return 0;
        }
        const auto itZero = bytes.find(regKey(addr, 0, cmd));
        out = (itZero != bytes.end()) ? itZero->second : 0;
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (cmd == 0x00 && (addr == 0x40 || addr == 0x42 || addr == 0x48)) {
            currentPage[addr] = val;
            return 0;
        }
        bytes[regKey(addr, pageFor(addr), cmd)] = val;
        return 0;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        const auto it = words.find(regKey(addr, pageFor(addr), cmd));
        out = (it != words.end()) ? it->second : 0;
        return 0;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        words[regKey(addr, pageFor(addr), cmd)] = val;
        return 0;
    }
    int readBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (!cmd || cmdLen < 1 || !out || outLen != 4) return -EINVAL;
        const auto it = dwords.find(regKey(addr, pageFor(addr), cmd[0]));
        const std::uint32_t v = (it != dwords.end()) ? it->second : 0;
        out[0] = static_cast<std::uint8_t>(v & 0xffu);
        out[1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
        out[2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
        out[3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
        return 0;
    }
    int writeBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (!cmd || cmdLen < 1 || !data || dataLen != 4) return -EINVAL;
        const std::uint32_t v = static_cast<std::uint32_t>(data[0]) |
                                (static_cast<std::uint32_t>(data[1]) << 8) |
                                (static_cast<std::uint32_t>(data[2]) << 16) |
                                (static_cast<std::uint32_t>(data[3]) << 24);
        dwords[regKey(addr, pageFor(addr), cmd[0])] = v;
        return 0;
    }
    int resetController() override { return 0; }
};

void decodeR8GptMb(const Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides) {
    const bool isApply = (result.action == "gpt-mb-apply");
    check(result.board == "gpt" && (isApply || result.action == "gpt-mb-refresh"),
          "Expected GPT MB capture action");
    checkAllowedKeys(inputs, {"strix_halo", "policy", "vrm2825", "vrm2901", "ec_0x28",
                              "button", "edits"},
                     "Unknown GPT MB capture field");
    const bool strixHalo = readBoolOpt(inputs, "strix_halo", true);
    const R8PanelPolicy policy = readPolicyOpt(inputs, R8PanelPolicy::FaithfulElfReplay);

    CaptureEcTransport ec;
    CaptureSmbusTransport smbus;

    if (inputs.has("vrm2825")) {
        const auto &v1 = inputs.at("vrm2825");
        checkAllowedKeys(v1, {"p0_5f", "p0_21", "p0_76", "p0_2b", "p0_24",
                              "p1_5f", "p1_21", "p1_76",
                              "p2_5f", "p2_21", "p2_76"},
                         "Unknown vrm2825 capture field");
        const auto loadW = [&](const char *k, std::uint8_t page, std::uint8_t reg) {
            if (v1.has(k)) {
                smbus.words[CaptureSmbusTransport::regKey(0x42, page, reg)] =
                    static_cast<std::uint16_t>(capture_json::uint(v1.at(k), 0xffffu));
            }
        };
        loadW("p0_5f", 0, 0x5f); loadW("p0_21", 0, 0x21); loadW("p0_76", 0, 0x76);
        loadW("p0_2b", 0, 0x2b); loadW("p0_24", 0, 0x24);
        loadW("p1_5f", 1, 0x5f); loadW("p1_21", 1, 0x21); loadW("p1_76", 1, 0x76);
        loadW("p2_5f", 2, 0x5f); loadW("p2_21", 2, 0x21); loadW("p2_76", 2, 0x76);
    }
    if (inputs.has("vrm2901")) {
        const auto &v2 = inputs.at("vrm2901");
        checkAllowedKeys(v2, {"p0_62", "p0_21", "p1_62", "p1_21", "p2_21", "p3_21"},
                         "Unknown vrm2901 capture field");
        const auto loadW = [&](const char *k, std::uint8_t page, std::uint8_t reg) {
            if (v2.has(k)) {
                smbus.words[CaptureSmbusTransport::regKey(0x48, page, reg)] =
                    static_cast<std::uint16_t>(capture_json::uint(v2.at(k), 0xffffu));
            }
        };
        loadW("p0_62", 0, 0x62); loadW("p0_21", 0, 0x21);
        loadW("p1_62", 1, 0x62); loadW("p1_21", 1, 0x21);
        loadW("p2_21", 2, 0x21); loadW("p3_21", 3, 0x21);
    }
    if (inputs.has("ec_0x28")) {
        const auto &aux = inputs.at("ec_0x28");
        checkAllowedKeys(aux, {"cmd_01", "cmd_02", "cmd_03"}, "Unknown ec_0x28 capture field");
        if (aux.has("cmd_01")) smbus.bytes[CaptureSmbusTransport::regKey(0x28, 0, 0x01)] = static_cast<std::uint8_t>(capture_json::uint(aux.at("cmd_01"), 255));
        if (aux.has("cmd_02")) smbus.bytes[CaptureSmbusTransport::regKey(0x28, 0, 0x02)] = static_cast<std::uint8_t>(capture_json::uint(aux.at("cmd_02"), 255));
        if (aux.has("cmd_03")) smbus.bytes[CaptureSmbusTransport::regKey(0x28, 0, 0x03)] = static_cast<std::uint8_t>(capture_json::uint(aux.at("cmd_03"), 255));
    }

    R8GptMbController ctl(&ec, &smbus, strixHalo, policy);
    result.panel = "gpt_mb";

    R8GptMbSnapshot snap;
    if (isApply) {
        const std::string button = readStringOpt(inputs, "button", "pushButton");
        check(button == "pushButton" || button == "pushButton_2" || button == "pushButton_5",
              "Unknown GPT MB button");
        std::map<std::string, std::string> merged;
        if (inputs.has("edits")) {
            const auto &eObj = inputs.at("edits");
            check(eObj.kind == Json::Object, "Expected GPT MB edits object");
            for (const auto &kv : eObj.members) {
                check(kv.second.kind == Json::String, "Expected GPT MB edit string");
                merged[kv.first] = kv.second.text;
            }
        }
        if (overrides) {
            for (const auto &kv : *overrides) merged[kv.first] = kv.second;
        }
        const auto getEdit = [&](const char *k) -> std::string {
            const auto it = merged.find(k);
            return (it != merged.end()) ? it->second : std::string();
        };

        R8GptMbApplyResult ar;
        if (button == "pushButton") {
            R8GptMbVoltageEdits ve;
            ve.vcore = getEdit("lineEdit");
            ve.vccd = getEdit("lineEdit_2");
            ve.vsoc = getEdit("lineEdit_3");
            ve.vddioA = getEdit("lineEdit_4");
            ve.vddioB = getEdit("lineEdit_5");
            ve.memVddqA = getEdit("lineEdit_6");
            ve.memVddqB = getEdit("lineEdit_7");
            ve.dramVddAOffset = getEdit("lineEdit_8");
            ve.dramVddBOffset = getEdit("lineEdit_9");
            ve.rail1v8 = getEdit("lineEdit_15");
            result.panelTextEdits.emplace_back("lineEdit", "Vcore", ve.vcore);
            result.panelTextEdits.emplace_back("lineEdit_2", "VCCD", ve.vccd);
            result.panelTextEdits.emplace_back("lineEdit_3", "VSOC", ve.vsoc);
            result.panelTextEdits.emplace_back("lineEdit_4", "VDDIO A", ve.vddioA);
            result.panelTextEdits.emplace_back("lineEdit_5", "VDDIO B", ve.vddioB);
            result.panelTextEdits.emplace_back("lineEdit_6", "MemVDDQ A", ve.memVddqA);
            result.panelTextEdits.emplace_back("lineEdit_7", "MemVDDQ B", ve.memVddqB);
            result.panelTextEdits.emplace_back("lineEdit_8", "DRAM VDD A Offset", ve.dramVddAOffset);
            result.panelTextEdits.emplace_back("lineEdit_9", "DRAM VDD B Offset", ve.dramVddBOffset);
            result.panelTextEdits.emplace_back("lineEdit_15", "1V8", ve.rail1v8);
            ar = ctl.applyVoltages(ve);
        } else if (button == "pushButton_2") {
            R8GptMbOcpEdits oe;
            oe.vcoreOcp = getEdit("lineEdit_12");
            oe.vccdOcp = getEdit("lineEdit_13");
            oe.vsocOcp = getEdit("lineEdit_14");
            result.panelTextEdits.emplace_back("lineEdit_12", "VCore OCP", oe.vcoreOcp);
            result.panelTextEdits.emplace_back("lineEdit_13", "VCCD OCP", oe.vccdOcp);
            result.panelTextEdits.emplace_back("lineEdit_14", "VSOC OCP", oe.vsocOcp);
            ar = ctl.applyOcp(oe);
        } else {
            R8GptMbVLimitEdits le;
            le.vmax = getEdit("lineEdit_20");
            le.vmin = getEdit("lineEdit_19");
            result.panelTextEdits.emplace_back("lineEdit_20", "VMax", le.vmax);
            result.panelTextEdits.emplace_back("lineEdit_19", "VMin", le.vmin);
            ar = ctl.applyVLimits(le);
        }
        result.fields.emplace_back(button, "Apply Status",
                                   std::to_string(ar.writesAttempted),
                                   ar.error == 0 ? (ar.showsDialog ? ar.dialogText : "Applied (silent)") : ar.detail);
        if (ar.legacyNegativeOffsetLost) {
            result.fields.emplace_back("legacy_quirk_touint", "Legacy toUInt Negative Offset Loss",
                                       "true", "Negative string parsed as 0 via toUInt");
        }
        if (ar.error != 0) {
            result.fields.emplace_back("apply_error", "Apply Error", std::to_string(ar.error), ar.detail);
        }
        snap = ar.snapshot;
    } else {
        check(!overrides, "GPT MB refresh capture has no editable controls");
        snap = ctl.refresh();
    }

    result.fields.emplace_back("label_8", "Vcore", "vrm2825:p0", std::to_string(snap.vcoreMv));
    result.fields.emplace_back("label_9", "VCCD", "vrm2825:p1", std::to_string(snap.vccdMv));
    result.fields.emplace_back("label_10", "VSOC", "vrm2825:p2", std::to_string(snap.vsocMv));
    result.fields.emplace_back("label_11", "VDDIO A", "vrm2901:p0", std::to_string(snap.vddioAMv));
    result.fields.emplace_back("label_12", "VDDIO B", "vrm2901:p1", std::to_string(snap.vddioBMv));
    result.fields.emplace_back("label_13", "MemVDDQ A", "vrm2901:p2", std::to_string(snap.memVddqAMv));
    result.fields.emplace_back("label_14", "MemVDDQ B", "vrm2901:p3", std::to_string(snap.memVddqBMv));
    result.fields.emplace_back("label_39", "VMax", "vrm2825:0x24", std::to_string(snap.vmaxMv));
    result.fields.emplace_back("label_42", "VMin", "vrm2825:0x2b", std::to_string(snap.vminMv));
    result.fields.emplace_back("label_28", "VCore OCP", "vrm2825:p0:0x76", std::to_string(snap.vcoreOcpA));
    result.fields.emplace_back("label_29", "VCCD OCP", "vrm2825:p1:0x76", std::to_string(snap.vccdOcpA));
    result.fields.emplace_back("label_30", "VSOC OCP", "vrm2825:p2:0x76", std::to_string(snap.vsocOcpA));
    result.fields.emplace_back("label_50", "DRAM VDD A Offset", formatByteHex(snap.rawDramVddA), std::to_string(snap.dramVddAOffsetMv));
    result.fields.emplace_back("label_16", "DRAM VDD B Offset", formatByteHex(snap.rawDramVddB), std::to_string(snap.dramVddBOffsetMv));
    result.fields.emplace_back("label_17", "1V8", formatByteHex(snap.raw1v8), std::to_string(snap.rail1v8Mv));
    if (snap.vrm2901EcStopLeakWitnessed) {
        result.fields.emplace_back("legacy_quirk_vrm2901_ec_leak", "VRM2901 EC-Stop Leak",
                                   "true", "Returned early without startec when (0x62 & 0x1f) != 7");
    }
    result.detail = isApply ? "GPT MB offline apply and refresh decoded." : "GPT MB offline refresh decoded.";
}

void decodeR8NvlMb3(const Json &inputs, BoardPanelResult &result,
                    const std::map<std::string, std::string> *overrides) {
    check(result.board == "nvl" &&
          (result.action == "nvl-mb3-refresh" ||
           result.action == "nvl-mb3-mode3-apply" ||
           result.action == "nvl-mb3-mode0-apply" ||
           result.action == "nvl-mb3-profile"),
          "Expected NVL MB3 capture action");
    checkAllowedKeys(inputs, {"mode", "policy", "vrm3701", "aux", "button", "edits", "vro_csv"},
                     "Unknown NVL MB3 capture field");
    int mode = 3;
    if (result.action == "nvl-mb3-mode0-apply") mode = 0;
    if (inputs.has("mode")) {
        const auto &mv = inputs.at("mode");
        check(mv.kind == Json::Number, "Expected numeric mode");
        std::int32_t parsedMode = 0;
        check(parseStrictInt32(mv.text, parsedMode, true), "Invalid mode value");
        mode = parsedMode;
    }
    const R8PanelPolicy policy = readPolicyOpt(inputs, R8PanelPolicy::FaithfulElfReplay);

    CaptureEcTransport ec;
    CaptureSmbusTransport nvlI2c;
    CaptureSmbusTransport mbSmb;
    CaptureSmbusTransport ecSmb;

    CaptureSmbusTransport &vrmBus = (mode == 3) ? nvlI2c : ecSmb;
    CaptureSmbusTransport &auxBus = (mode == 3) ? mbSmb : ecSmb;

    if (inputs.has("vrm3701")) {
        const auto &v = inputs.at("vrm3701");
        checkAllowedKeys(v, {"p0_cf", "p0_21", "p1_cf", "p1_21", "p2_cf", "p2_21",
                             "p51_02", "p55_02", "p52_64", "p56_64"},
                         "Unknown vrm3701 capture field");
        const auto loadW = [&](const char *k, std::uint8_t page, std::uint8_t reg) {
            if (v.has(k)) vrmBus.words[CaptureSmbusTransport::regKey(0x40, page, reg)] =
                static_cast<std::uint16_t>(capture_json::uint(v.at(k), 0xffffu));
        };
        const auto loadB = [&](const char *k, std::uint8_t page, std::uint8_t reg) {
            if (v.has(k)) vrmBus.bytes[CaptureSmbusTransport::regKey(0x40, page, reg)] =
                static_cast<std::uint8_t>(capture_json::uint(v.at(k), 255u));
        };
        loadW("p0_cf", 0, 0xcf); loadW("p0_21", 0, 0x21);
        loadW("p1_cf", 1, 0xcf); loadW("p1_21", 1, 0x21);
        loadW("p2_cf", 2, 0xcf); loadW("p2_21", 2, 0x21);
        loadW("p51_02", 0x51, 0x02); loadW("p55_02", 0x55, 0x02);
        loadB("p52_64", 0x52, 0x64); loadB("p56_64", 0x56, 0x64);
    }
    if (inputs.has("aux")) {
        const auto &a = inputs.at("aux");
        checkAllowedKeys(a, {"0x20_1", "0x20_2", "0x20_3",
                             "0x22_1", "0x22_2", "0x22_3",
                             "0x2a_1", "0x2a_2", "0x2a_3"},
                         "Unknown NVL aux capture field");
        const auto loadAux = [&](const char *k, std::uint8_t addr, std::uint8_t cmd) {
            if (a.has(k)) auxBus.bytes[CaptureSmbusTransport::regKey(addr, 0, cmd)] =
                static_cast<std::uint8_t>(capture_json::uint(a.at(k), 255u));
        };
        loadAux("0x20_1", 0x20, 1); loadAux("0x20_2", 0x20, 2); loadAux("0x20_3", 0x20, 3);
        loadAux("0x22_1", 0x22, 1); loadAux("0x22_2", 0x22, 2); loadAux("0x22_3", 0x22, 3);
        loadAux("0x2a_1", 0x2a, 1); loadAux("0x2a_2", 0x2a, 2); loadAux("0x2a_3", 0x2a, 3);
    }

    R8NvlMb3Controller ctl(mode, &ec, &nvlI2c, &mbSmb, &ecSmb, policy);
    result.panel = "nvl_mb3";
    result.fields.emplace_back("mode", "Constructor Mode", std::to_string(mode),
                               ctl.isValid() ? (mode == 3 ? "mode3 (vrm3701(3)+MB_SMB)" : "mode0 (vrm3701(0)+ECSMB)")
                                             : "invalid (rejected)");
    if (!ctl.isValid()) {
        result.detail = "Invalid nvl_mb3 mode cleanly rejected without NULL dereference.";
        return;
    }

    R8NvlMb3Snapshot snap;
    if (result.action == "nvl-mb3-refresh") {
        check(!overrides, "NVL MB3 refresh capture has no editable controls");
        snap = ctl.refresh();
    } else if (result.action == "nvl-mb3-profile") {
        std::string csv = readStringOpt(inputs, "vro_csv");
        if (overrides && overrides->count("vro_csv")) csv = overrides->at("vro_csv");
        result.panelTextEdits.emplace_back("vro_csv", "Profile CSV", csv);
        if (csv.empty()) {
            std::string saved;
            const int rc = ctl.saveProfileCsv(saved);
            result.fields.emplace_back("pushButton_3", "Save Profile (.vro)", std::to_string(rc), saved);
            snap = ctl.refresh();
        } else {
            const auto ar = ctl.loadProfileCsv(csv);
            result.fields.emplace_back("pushButton_4", "Load Profile (.vro)",
                                       std::to_string(ar.writesAttempted),
                                       ar.error == 0 ? ar.dialogText : ar.detail);
            snap = ar.snapshot;
        }
    } else {
        const std::string button = readStringOpt(inputs, "button", "pushButton");
        check(button == "pushButton" || button == "pushButton_2", "Unknown NVL MB3 apply button");
        std::map<std::string, std::string> merged;
        if (inputs.has("edits")) {
            const auto &eObj = inputs.at("edits");
            check(eObj.kind == Json::Object, "Expected NVL MB3 edits object");
            for (const auto &kv : eObj.members) {
                check(kv.second.kind == Json::String, "Expected NVL MB3 edit string");
                merged[kv.first] = kv.second.text;
            }
        }
        if (overrides) {
            for (const auto &kv : *overrides) merged[kv.first] = kv.second;
        }
        const auto getEdit = [&](const char *k) -> std::string {
            const auto it = merged.find(k);
            return (it != merged.end()) ? it->second : std::string();
        };

        R8NvlMb3ApplyResult ar;
        if (button == "pushButton") {
            R8NvlMb3VoltageEdits ve;
            ve.vcore = getEdit("lineEdit");
            ve.gt = getEdit("lineEdit_16");
            ve.vccsa = getEdit("lineEdit_2");
            ve.vccio = getEdit("lineEdit_3");
            ve.rail1v8Cpu = getEdit("lineEdit_4");
            ve.rail1v8Soc = getEdit("lineEdit_5");
            ve.rail1v8Quiet = getEdit("lineEdit_6");
            ve.vnnaon = getEdit("lineEdit_7");
            ve.mcVolt = getEdit("lineEdit_13");
            ve.rail1v8A = getEdit("lineEdit_14");
            ve.rail0v85 = getEdit("lineEdit_17");
            ve.rail1v25 = getEdit("lineEdit_15");
            result.panelTextEdits.emplace_back("lineEdit", "Vcore", ve.vcore);
            result.panelTextEdits.emplace_back("lineEdit_16", "GT", ve.gt);
            result.panelTextEdits.emplace_back("lineEdit_2", "VCCSA", ve.vccsa);
            result.panelTextEdits.emplace_back("lineEdit_3", "VCCIO", ve.vccio);
            result.panelTextEdits.emplace_back("lineEdit_4", "1.8V_CPU", ve.rail1v8Cpu);
            result.panelTextEdits.emplace_back("lineEdit_5", "1.8V_SOC", ve.rail1v8Soc);
            result.panelTextEdits.emplace_back("lineEdit_6", "1.8V_Quiet", ve.rail1v8Quiet);
            result.panelTextEdits.emplace_back("lineEdit_7", "VNNAON", ve.vnnaon);
            result.panelTextEdits.emplace_back("lineEdit_13", "MC Volt", ve.mcVolt);
            result.panelTextEdits.emplace_back("lineEdit_14", "1.8V_A", ve.rail1v8A);
            result.panelTextEdits.emplace_back("lineEdit_17", "0.85V", ve.rail0v85);
            result.panelTextEdits.emplace_back("lineEdit_15", "1.25V", ve.rail1v25);
            ar = ctl.applyVoltages(ve);
        } else {
            R8NvlMb3TuningEdits te;
            te.vcoreOffset = getEdit("lineEdit_21");
            te.vcoreLl = getEdit("lineEdit_8");
            te.vccsaLl = getEdit("lineEdit_9");
            te.vcoreOcp = getEdit("lineEdit_10");
            te.vccsaOcp = getEdit("lineEdit_11");
            result.panelTextEdits.emplace_back("lineEdit_21", "VCore Offset", te.vcoreOffset);
            result.panelTextEdits.emplace_back("lineEdit_8", "VCore LL", te.vcoreLl);
            result.panelTextEdits.emplace_back("lineEdit_9", "VCCSA LL", te.vccsaLl);
            result.panelTextEdits.emplace_back("lineEdit_10", "VCore OCP", te.vcoreOcp);
            result.panelTextEdits.emplace_back("lineEdit_11", "VCCSA OCP", te.vccsaOcp);
            ar = ctl.applyTuning(te);
        }
        result.fields.emplace_back(button, "Apply Status", std::to_string(ar.writesAttempted),
                                   ar.error == 0 ? ar.dialogText : ar.detail);
        if (ar.legacyGtLoop0BugWitnessed) {
            result.fields.emplace_back("legacy_quirk_gt_loop0", "Legacy GT Loop-0 Alias",
                                       "true", "vrm3701::wr_vcore2 overwrote loop 0 (Vcore)");
        }
        snap = ar.snapshot;
    }

    for (const auto &lbl : snap.labels) {
        result.fields.emplace_back(lbl.objectName, lbl.caption, lbl.hidden ? "hidden" : "visible",
                                   lbl.text, !lbl.hidden);
    }
    result.detail = "NVL MB3 offline capture decoded.";
}

void decodeR8PressureChart(const Json &inputs, BoardPanelResult &result,
                           const std::map<std::string, std::string> *overrides) {
    check(!overrides, "Force Sensor captures are read-only");
    const bool isNvl = (result.action == "nvl-pressure-chart");
    check(result.board == "global" && (isNvl || result.action == "old-pressure-chart"),
          "Expected pressure chart capture action");

    if (isNvl) {
        checkAllowedKeys(inputs, {"ec_bank2_0x0b_0x12"}, "Unknown NVL pressure capture field");
        const auto &arr = inputs.at("ec_bank2_0x0b_0x12");
        check(arr.kind == Json::Array && arr.items.size() == 8, "Expected 8 EC bank-2 sensor bytes");
        R8NvlPressureEngine engine;
        for (std::size_t i = 0; i < 8; ++i) {
            const int val = static_cast<int>(capture_json::uint(arr.items[i], 255));
            engine.onSample(static_cast<int>(i), val, 100000);
        }
        const auto &names = r8NvlPressureSensorNames();
        const auto &frame = engine.frame();
        result.panel = "NVLPressureChartWidget";
        for (std::size_t i = 0; i < 8; ++i) {
            result.fields.emplace_back(
                names[i],
                std::string(names[i]) + " (" + formatRgbHex(frame.colors[i]) + ")",
                formatByteHex(static_cast<std::uint8_t>(frame.displayValues[i])),
                std::to_string(frame.displayValues[i]) + "%");
        }
        result.detail = "Mount Compass 8-sensor EC bank 2 snapshot decoded.";
    } else {
        checkAllowedKeys(inputs, {"ec_bank3_raw16", "led_mode", "policy"}, "Unknown old pressure capture field");
        const R8PanelPolicy policy = readPolicyOpt(inputs, R8PanelPolicy::FaithfulElfReplay);
        const auto &arr = inputs.at("ec_bank3_raw16");
        check(arr.kind == Json::Array && arr.items.size() == 4, "Expected 4 EC bank-3 16-bit sensor words");
        result.panel = "PressureChartWidget";
        for (std::size_t i = 0; i < 4; ++i) {
            const auto raw16 = static_cast<std::uint16_t>(capture_json::uint(arr.items[i], 0xffffu));
            const auto r = r8OldForceDecodeRaw16(i, raw16, policy);
            result.fields.emplace_back(
                r.name,
                std::string(r.name) + " (" + std::to_string(r.millivolts) + " mV, " + formatRgbHex(r.color) + ")",
                formatWordHex(raw16),
                std::to_string(r.gfPerCm2) + " gf/cm2 (" + std::to_string(r.barPercent) + "%)");
        }
        if (inputs.has("led_mode")) {
            const unsigned rawLed = capture_json::uint(inputs.at("led_mode"), 255);
            const unsigned shown = (policy == R8PanelPolicy::FaithfulElfReplay)
                ? std::min(rawLed, 2u)
                : std::min(rawLed, 3u);
            result.fields.emplace_back("led_mode", "LED Mode (bank 1 0xa0)",
                                       formatByteHex(static_cast<std::uint8_t>(rawLed)),
                                       std::to_string(shown));
        }
        result.detail = "Legacy 4-corner EC_FORCE_SENSOR bank 3 snapshot decoded.";
    }
}

} // namespace

// ============================================================================
// 1. gpt_mb Implementation
// ============================================================================

int r8GptDecodeDramOffsetByte(std::uint8_t raw) {
    const int mag = static_cast<int>(raw & 0x7fu) * 10;
    return (raw & 0x80u) ? -mag : mag;
}

std::uint8_t r8GptEncodeDramOffsetMv(int offsetMv, R8PanelPolicy policy) {
    if (policy == R8PanelPolicy::SafeHardwareWrite) {
        const int clamped = clampInt(offsetMv, -1270, 1270);
        if (clamped >= 0) {
            return static_cast<std::uint8_t>(clamped / 10);
        }
        return static_cast<std::uint8_t>(((-clamped) / 10) | 0x80);
    }
    // FaithfulElfReplay: exact x86 formula after toUInt->int32 cast
    if (offsetMv >= 0) {
        return static_cast<std::uint8_t>((offsetMv / 10) & 0xff);
    }
    return static_cast<std::uint8_t>((((-offsetMv) / 10) | 0x80) & 0xff);
}

int r8GptDecode1v8Byte(std::uint8_t raw) {
    // INVERTED bit-7 sign: bit 7 == 1 => +mag, bit 7 == 0 => -mag, base 1800 mV
    const int mag = static_cast<int>(raw & 0x7fu) * 10;
    return 1800 + ((raw & 0x80u) ? mag : -mag);
}

std::uint8_t r8GptEncode1v8Mv(int mv, R8PanelPolicy policy) {
    if (policy == R8PanelPolicy::SafeHardwareWrite) {
        const int clamped = clampInt(mv, 530, 3070);
        if (clamped <= 1799) {
            return static_cast<std::uint8_t>((1800 - clamped) / 10);
        }
        return static_cast<std::uint8_t>(((clamped - 1800) / 10) | 0x80);
    }
    // FaithfulElfReplay: unclamped
    if (mv <= 1799) {
        return static_cast<std::uint8_t>(((1800 - mv) / 10) & 0xff);
    }
    return static_cast<std::uint8_t>((((mv - 1800) / 10) | 0x80) & 0xff);
}

R8GptMbController::R8GptMbController(R8EcTransport *ec,
                                     R8SmbusI2cTransport *ecSmbus,
                                     bool strixHalo,
                                     R8PanelPolicy policy)
    : ec_(ec), ecSmbus_(ecSmbus), strixHalo_(strixHalo), policy_(policy) {}

R8BusProbeStatus R8GptMbController::probeVrm1Presence(R8BusStatus *diag) {
    if (!ecSmbus_) {
        if (diag) {
            diag->error = -ENODEV;
            diag->polls = 0;
            diag->rawStatus = 0;
        }
        return R8BusProbeStatus::BusError;
    }
    return ecSmbus_->probeAddress(kVrm2825Addr, diag);
}

int R8GptMbController::stopEcVrm2825() {
    if (!ec_) return 0;
    std::uint8_t reg40 = 0;
    int rc = ec_->readEcRamByte(0, 0x40, reg40);
    if (rc != 0) return rc;
    rc = ec_->writeEcRamByte(0, 0x40, static_cast<std::uint8_t>(reg40 & 0xbfu));
    if (rc != 0) return rc;
    return ec_->stopEc();
}

int R8GptMbController::startEcVrm() {
    if (!ec_) return 0;
    return ec_->startEc();
}

int R8GptMbController::vrm2825ReadRailMv(std::uint8_t page, int &outMv, int &resumeErr) {
    outMv = 0;
    if (!ecSmbus_) return -ENODEV;
    int rc = stopEcVrm2825();
    if (rc != 0) return rc;
    std::uint16_t w5f = 0;
    std::uint16_t w21 = 0;
    rc = ecSmbus_->writeByte(kVrm2825Addr, 0x00, page);
    if (rc == 0) rc = ecSmbus_->readWord(kVrm2825Addr, 0x5f, w5f);
    if (rc == 0) {
        if ((w5f & 0x0200u) == 0u) {
            outMv = 0;
        } else {
            rc = ecSmbus_->readWord(kVrm2825Addr, 0x21, w21);
            if (rc == 0) outMv = static_cast<int>(w21) * 5;
        }
    }
    const int startRc = startEcVrm();
    if (resumeErr == 0 && startRc != 0) resumeErr = startRc;
    return rc;
}

int R8GptMbController::vrm2825WriteRailMv(std::uint8_t page, int mv, int &resumeErr) {
    if (!ecSmbus_) return -ENODEV;
    int rc = stopEcVrm2825();
    if (rc != 0) return rc;
    std::uint16_t w5f = 0;
    rc = ecSmbus_->writeByte(kVrm2825Addr, 0x00, page);
    if (rc == 0) rc = ecSmbus_->readWord(kVrm2825Addr, 0x5f, w5f);
    if (rc == 0) {
        if (mv <= 4) {
            rc = ecSmbus_->writeWord(kVrm2825Addr, 0x5f, static_cast<std::uint16_t>(w5f & 0xfdffu));
        } else {
            rc = ecSmbus_->writeWord(kVrm2825Addr, 0x5f, static_cast<std::uint16_t>(w5f | 0x0200u));
            if (rc == 0) {
                rc = ecSmbus_->writeWord(kVrm2825Addr, 0x21, static_cast<std::uint16_t>(mv / 5));
            }
        }
    }
    const int startRc = startEcVrm();
    if (resumeErr == 0 && startRc != 0) resumeErr = startRc;
    return rc;
}

int R8GptMbController::vrm2825ReadOcpA(std::uint8_t page, int &outA, int &resumeErr) {
    outA = 0;
    if (!ecSmbus_) return -ENODEV;
    int rc = stopEcVrm2825();
    if (rc != 0) return rc;
    std::uint16_t w76 = 0;
    rc = ecSmbus_->writeByte(kVrm2825Addr, 0x00, page);
    if (rc == 0) rc = ecSmbus_->readWord(kVrm2825Addr, 0x76, w76);
    if (rc == 0) {
        const int hi = static_cast<int>((w76 >> 8) & 0xffu);
        if (page == 0) outA = hi * 2;
        else if (page == 1) outA = hi;
        else outA = hi / 2;
    }
    const int startRc = startEcVrm();
    if (resumeErr == 0 && startRc != 0) resumeErr = startRc;
    return rc;
}

int R8GptMbController::vrm2825WriteOcpA(std::uint8_t page, int amps, int &resumeErr) {
    if (!ecSmbus_) return -ENODEV;
    if (policy_ == R8PanelPolicy::SafeHardwareWrite && amps < 0) return -EINVAL;
    const double scale = (page == 0) ? 0.5 : (page == 1 ? 1.0 : 2.0);
    double scaled = static_cast<double>(amps) * scale;
    if (scaled > 255.0) scaled = 255.0;
    if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
        if (scaled < 0.0) scaled = 0.0;
    } else if (scaled < -2147483648.0) {
        scaled = -2147483648.0;
    }
    const int codeInt = static_cast<int>(scaled);
    const std::uint8_t code = static_cast<std::uint8_t>(codeInt & 0xff);

    int rc = stopEcVrm2825();
    if (rc != 0) return rc;
    std::uint16_t w76 = 0;
    std::uint16_t w75 = 0;
    std::uint16_t w5f = 0;
    rc = ecSmbus_->writeByte(kVrm2825Addr, 0x00, page);
    if (rc == 0) rc = ecSmbus_->readWord(kVrm2825Addr, 0x76, w76);
    if (rc == 0) {
        const std::uint16_t next76 = static_cast<std::uint16_t>((w76 & 0x0007u) | 0x0030u | (static_cast<unsigned>(code) << 8u));
        rc = ecSmbus_->writeWord(kVrm2825Addr, 0x76, next76);
    }
    if (rc == 0) rc = ecSmbus_->readWord(kVrm2825Addr, 0x75, w75);
    if (rc == 0) {
        const std::uint16_t next75 = static_cast<std::uint16_t>((w75 & 0x008fu) | 0x0070u | (static_cast<unsigned>(code) << 8u));
        rc = ecSmbus_->writeWord(kVrm2825Addr, 0x75, next75);
    }
    if (rc == 0) rc = ecSmbus_->readWord(kVrm2825Addr, 0x5f, w5f);
    if (rc == 0) {
        rc = ecSmbus_->writeWord(kVrm2825Addr, 0x5f, static_cast<std::uint16_t>(w5f | 0x0008u));
    }
    const int startRc = startEcVrm();
    if (resumeErr == 0 && startRc != 0) resumeErr = startRc;
    return rc;
}

int R8GptMbController::vrm2825ReadVMinMv(int &outMv, int &resumeErr) {
    outMv = 0;
    if (!ecSmbus_) return -ENODEV;
    int rc = stopEcVrm2825();
    if (rc != 0) return rc;
    std::uint16_t w2b = 0;
    rc = ecSmbus_->writeByte(kVrm2825Addr, 0x00, 0x00);
    if (rc == 0) rc = ecSmbus_->readWord(kVrm2825Addr, 0x2b, w2b);
    if (rc == 0) outMv = static_cast<int>(w2b & 0xffu) * 5;
    const int startRc = startEcVrm();
    if (resumeErr == 0 && startRc != 0) resumeErr = startRc;
    return rc;
}

int R8GptMbController::vrm2825ReadVMaxMv(int &outMv, int &resumeErr) {
    outMv = 0;
    if (!ecSmbus_) return -ENODEV;
    int rc = stopEcVrm2825();
    if (rc != 0) return rc;
    std::uint16_t w24 = 0;
    rc = ecSmbus_->writeByte(kVrm2825Addr, 0x00, 0x00);
    if (rc == 0) rc = ecSmbus_->readWord(kVrm2825Addr, 0x24, w24);
    if (rc == 0) outMv = static_cast<int>(w24 & 0xffu) * 20;
    const int startRc = startEcVrm();
    if (resumeErr == 0 && startRc != 0) resumeErr = startRc;
    return rc;
}

int R8GptMbController::vrm2825WriteVMinMv(int mv, int &resumeErr) {
    if (!ecSmbus_) return -ENODEV;
    int codeInt = mv / 5;
    if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
        codeInt = clampInt(codeInt, 0, 255); // Prevents 8-bit wrap above 1275 mV
    }
    const std::uint8_t lowByte = static_cast<std::uint8_t>(codeInt & 0xff);
    int rc = stopEcVrm2825();
    if (rc != 0) return rc;
    std::uint16_t w2b = 0;
    rc = ecSmbus_->writeByte(kVrm2825Addr, 0x00, 0x00);
    if (rc == 0) rc = ecSmbus_->readWord(kVrm2825Addr, 0x2b, w2b);
    if (rc == 0) {
        rc = ecSmbus_->writeWord(kVrm2825Addr, 0x2b, static_cast<std::uint16_t>((w2b & 0xff00u) | lowByte));
    }
    const int startRc = startEcVrm();
    if (resumeErr == 0 && startRc != 0) resumeErr = startRc;
    return rc;
}

int R8GptMbController::vrm2825WriteVMaxMv(int mv, int &resumeErr) {
    if (!ecSmbus_) return -ENODEV;
    int codeInt = mv / 20;
    if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
        codeInt = clampInt(codeInt, 0, 255); // Prevents 8-bit wrap above 5100 mV
    }
    const std::uint8_t lowByte = static_cast<std::uint8_t>(codeInt & 0xff);
    int rc = stopEcVrm2825();
    if (rc != 0) return rc;
    std::uint16_t w24 = 0;
    rc = ecSmbus_->writeByte(kVrm2825Addr, 0x00, 0x00);
    if (rc == 0) rc = ecSmbus_->readWord(kVrm2825Addr, 0x24, w24);
    if (rc == 0) {
        rc = ecSmbus_->writeWord(kVrm2825Addr, 0x24, static_cast<std::uint16_t>((w24 & 0xff00u) | lowByte));
    }
    const int startRc = startEcVrm();
    if (resumeErr == 0 && startRc != 0) resumeErr = startRc;
    return rc;
}

int R8GptMbController::vrm2901ReadRailMv(std::uint8_t page, int &outMv, bool &inactiveGate,
                                         bool &ecLeakWitnessed, int &resumeErr) {
    outMv = 0;
    inactiveGate = false;
    if (!ecSmbus_) return -ENODEV;
    R8EcArbitrationGuard guard(ec_, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    int rc = ecSmbus_->writeByte(kVrm2901Addr, 0x00, page);
    if (rc != 0) return rc;

    if (strixHalo_) {
        // Pages 0 and 1 check (0x62 & 0x1f) == 7; pages 2 and 3 skip 0x62 check.
        if (page == 0 || page == 1) {
            std::uint16_t w62 = 0;
            rc = ecSmbus_->readWord(kVrm2901Addr, 0x62, w62);
            if (rc != 0) return rc;
            if ((w62 & 0x1fu) != 7u) {
                inactiveGate = true;
                outMv = 0;
                if (policy_ == R8PanelPolicy::FaithfulElfReplay) {
                    // Record witness of legacy early return that omitted startec()
                    // Note: we still release our guard cleanly unless explicitly left
                    // to caller, so we witness the condition without corrupting host EC!
                    ecLeakWitnessed = true;
                }
                return 0;
            }
        }
        std::uint16_t w21 = 0;
        rc = ecSmbus_->readWord(kVrm2901Addr, 0x21, w21);
        if (rc != 0) return rc;
        outMv = 245 + 5 * static_cast<int>(w21);
    } else {
        std::uint16_t w21 = 0;
        rc = ecSmbus_->readWord(kVrm2901Addr, 0x21, w21);
        if (rc != 0) return rc;
        const std::uint8_t raw8 = static_cast<std::uint8_t>(w21 & 0xffu);
        outMv = static_cast<int>(static_cast<std::uint16_t>(490u + 10u * static_cast<unsigned>(raw8)));
    }
    return 0;
}

int R8GptMbController::vrm2901WriteRailMv(std::uint8_t page, int mv, int &resumeErr) {
    if (!ecSmbus_) return -ENODEV;
    if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
        if (strixHalo_ && mv < 245) return -EINVAL;
        if (!strixHalo_ && (mv < 490 || mv > 3040)) return -EINVAL;
    }
    R8EcArbitrationGuard guard(ec_, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    int rc = ecSmbus_->writeByte(kVrm2901Addr, 0x00, page);
    if (rc != 0) return rc;
    if (strixHalo_) {
        std::uint16_t discarded62 = 0;
        rc = ecSmbus_->readWord(kVrm2901Addr, 0x62, discarded62);
        if (rc == 0) rc = ecSmbus_->writeWord(kVrm2901Addr, 0x62, 0x5007u);
        if (rc == 0) {
            const std::uint16_t code = static_cast<std::uint16_t>((mv - 245) / 5);
            rc = ecSmbus_->writeWord(kVrm2901Addr, 0x21, code);
        }
    } else {
        const std::uint16_t code = static_cast<std::uint16_t>((mv - 490) / 10);
        rc = ecSmbus_->writeWord(kVrm2901Addr, 0x21, code);
    }
    return rc;
}

R8GptMbSnapshot R8GptMbController::refresh() {
    R8GptMbSnapshot snap;
    snap.strixHalo = strixHalo_;
    if (!ecSmbus_) {
        snap.error = -ENODEV;
        snap.failedStep = "transport";
        return snap;
    }
    const auto fail = [&](int rc, const char *step) -> R8GptMbSnapshot {
        snap.error = rc;
        snap.failedStep = step;
        return snap;
    };

    // Exact 12-step refresh sequence from gpt_mb::refresh() (Section 1.6)
    int rc = vrm2825ReadRailMv(0, snap.vcoreMv, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm1.rd_vcore");
    rc = vrm2825ReadRailMv(1, snap.vccdMv, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm1.rd_vcore2");
    rc = vrm2825ReadRailMv(2, snap.vsocMv, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm1.rd_vcore3");

    bool unusedGate = false;
    rc = vrm2901ReadRailMv(0, snap.vddioAMv, snap.vrm2901VddioAInactive, snap.vrm2901EcStopLeakWitnessed, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm2.rd_vcore");
    rc = vrm2901ReadRailMv(1, snap.vddioBMv, snap.vrm2901VddioBInactive, snap.vrm2901EcStopLeakWitnessed, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm2.rd_vcore2");
    rc = vrm2901ReadRailMv(2, snap.memVddqAMv, unusedGate, snap.vrm2901EcStopLeakWitnessed, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm2.rd_vcore3");
    rc = vrm2901ReadRailMv(3, snap.memVddqBMv, unusedGate, snap.vrm2901EcStopLeakWitnessed, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm2.rd_vcore4");

    // Step 8: reads vmin first, vmax second (labels updated vmax first, vmin second)
    rc = vrm2825ReadVMinMv(snap.vminMv, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm1.get_vmin");
    rc = vrm2825ReadVMaxMv(snap.vmaxMv, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm1.get_vmax");

    // Step 9: OCP 1/2/3
    rc = vrm2825ReadOcpA(0, snap.vcoreOcpA, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm1.rd_ocp1");
    rc = vrm2825ReadOcpA(1, snap.vccdOcpA, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm1.rd_ocp2");
    rc = vrm2825ReadOcpA(2, snap.vsocOcpA, snap.resumeError);
    if (rc != 0) return fail(rc, "vrm1.rd_ocp3");

    // Steps 10-12: EC-SMBus 0x28 cmd 0x02, 0x03, 0x01 (no stopec/startec)
    rc = ecSmbus_->readByte(kEcAuxAddr, 0x02, snap.rawDramVddA);
    if (rc != 0) return fail(rc, "ecsmb_0x28.0x02");
    snap.dramVddAOffsetMv = r8GptDecodeDramOffsetByte(snap.rawDramVddA);

    rc = ecSmbus_->readByte(kEcAuxAddr, 0x03, snap.rawDramVddB);
    if (rc != 0) return fail(rc, "ecsmb_0x28.0x03");
    snap.dramVddBOffsetMv = r8GptDecodeDramOffsetByte(snap.rawDramVddB);

    rc = ecSmbus_->readByte(kEcAuxAddr, 0x01, snap.raw1v8);
    if (rc != 0) return fail(rc, "ecsmb_0x28.0x01");
    snap.rail1v8Mv = r8GptDecode1v8Byte(snap.raw1v8);

    if (snap.resumeError != 0) {
        snap.error = snap.resumeError;
        snap.failedStep = "startEc";
    }
    return snap;
}

R8GptMbApplyResult R8GptMbController::applyVoltages(const R8GptMbVoltageEdits &edits) {
    R8GptMbApplyResult res;
    res.showsDialog = true;
    res.dialogTitle = "Write";
    res.dialogText = "Applied!";
    if (!ecSmbus_) {
        res.error = -ENODEV;
        res.detail = "Missing EC-SMBus transport";
        return res;
    }

    struct FieldSpec {
        const char *control;
        const std::string *text;
        bool signedSafe;
        int safeMin;
        int upperClamp; // -1 = none
        bool isVrm2901;
    };
    const int vrm2901Min = strixHalo_ ? 245 : 490;
    const std::array<FieldSpec, 10> specs{{
        {"lineEdit",    &edits.vcore,          false, 0,          1550, false},
        {"lineEdit_2",  &edits.vccd,           false, 0,          1550, false},
        {"lineEdit_3",  &edits.vsoc,           false, 0,          1550, false},
        {"lineEdit_4",  &edits.vddioA,         false, vrm2901Min, 1700, true},
        {"lineEdit_5",  &edits.vddioB,         false, vrm2901Min, 1700, true},
        {"lineEdit_6",  &edits.memVddqA,       false, vrm2901Min, 2000, true},
        {"lineEdit_7",  &edits.memVddqB,       false, vrm2901Min, 2000, true},
        {"lineEdit_8",  &edits.dramVddAOffset, true,  -1270,      1270, false},
        {"lineEdit_9",  &edits.dramVddBOffset, true,  -1270,      1270, false},
        {"lineEdit_15", &edits.rail1v8,        false, 530,        3070, false}
    }};

    std::array<bool, 10> active{};
    std::array<std::int32_t, 10> parsed{};

    // Validate ALL inputs before touching hardware in SafeHardwareWrite mode!
    for (std::size_t i = 0; i < specs.size(); ++i) {
        const std::string &txt = *specs[i].text;
        if (txt.empty()) continue;
        active[i] = true;
        if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
            std::int32_t val = 0;
            if (!parseStrictInt32(txt, val, specs[i].signedSafe)) {
                res.error = -EINVAL;
                res.invalidControl = specs[i].control;
                res.detail = std::string("Invalid numeric value in ") + specs[i].control;
                return res;
            }
            if (specs[i].isVrm2901 && val < specs[i].safeMin) {
                res.error = -EINVAL;
                res.invalidControl = specs[i].control;
                res.detail = std::string("Voltage below VRM2901 minimum in ") + specs[i].control;
                return res;
            }
            if (val < specs[i].safeMin) val = specs[i].safeMin;
            if (specs[i].upperClamp >= 0 && val > specs[i].upperClamp) val = specs[i].upperClamp;
            parsed[i] = val;
        } else {
            // FaithfulElfReplay: toUInt(nullptr, 10) -> int32_t -> signed cmovle clamp
            const std::uint32_t u = static_cast<std::uint32_t>(boardQtEditNumber(txt, false));
            std::int32_t s = static_cast<std::int32_t>(u);
            if ((i == 7 || i == 8)) {
                std::int32_t signedCheck = 0;
                if (parseStrictInt32(txt, signedCheck, true) && signedCheck < 0) {
                    res.legacyNegativeOffsetLost = true;
                }
            }
            if (i <= 6 && s > specs[i].upperClamp) s = specs[i].upperClamp;
            parsed[i] = s;
        }
    }

    int rc = 0;
    for (std::size_t i = 0; i < specs.size() && rc == 0; ++i) {
        if (!active[i]) continue;
        ++res.writesAttempted;
        if (i <= 2) {
            rc = vrm2825WriteRailMv(static_cast<std::uint8_t>(i), parsed[i], res.resumeError);
        } else if (i <= 6) {
            rc = vrm2901WriteRailMv(static_cast<std::uint8_t>(i - 3), parsed[i], res.resumeError);
        } else if (i == 7) {
            rc = ecSmbus_->writeByte(kEcAuxAddr, 0x02, r8GptEncodeDramOffsetMv(parsed[i], policy_));
        } else if (i == 8) {
            rc = ecSmbus_->writeByte(kEcAuxAddr, 0x03, r8GptEncodeDramOffsetMv(parsed[i], policy_));
        } else {
            rc = ecSmbus_->writeByte(kEcAuxAddr, 0x01, r8GptEncode1v8Mv(parsed[i], policy_));
        }
        if (rc != 0) {
            res.error = rc;
            res.invalidControl = specs[i].control;
            res.detail = std::string("Hardware write failed for ") + specs[i].control;
        }
    }

    if (res.error == 0 && res.resumeError != 0) {
        res.error = res.resumeError;
        res.detail = "EC resume failed after voltage write";
    }
    res.snapshot = refresh();
    if (res.error == 0 && res.snapshot.error != 0) {
        res.error = res.snapshot.error;
        res.detail = "Refresh failed after voltage write: " + res.snapshot.failedStep;
    }
    return res;
}

R8GptMbApplyResult R8GptMbController::applyOcp(const R8GptMbOcpEdits &edits) {
    R8GptMbApplyResult res;
    res.showsDialog = true;
    res.dialogTitle = "Write";
    res.dialogText = "Applied!";
    if (!ecSmbus_) {
        res.error = -ENODEV;
        res.detail = "Missing EC-SMBus transport";
        return res;
    }

    const std::array<const char *, 3> names{{"lineEdit_12", "lineEdit_13", "lineEdit_14"}};
    const std::array<const std::string *, 3> texts{{&edits.vcoreOcp, &edits.vccdOcp, &edits.vsocOcp}};
    std::array<bool, 3> active{};
    std::array<std::int32_t, 3> parsed{};

    for (std::size_t i = 0; i < 3; ++i) {
        if (texts[i]->empty()) continue;
        active[i] = true;
        if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
            std::int32_t v = 0;
            if (!parseStrictInt32(*texts[i], v, true) || v < 0) {
                res.error = -EINVAL;
                res.invalidControl = names[i];
                res.detail = std::string("Invalid OCP value in ") + names[i];
                return res;
            }
            parsed[i] = v;
        } else {
            parsed[i] = static_cast<std::int32_t>(boardQtEditNumber(*texts[i], true));
        }
    }

    for (std::size_t i = 0; i < 3; ++i) {
        if (!active[i]) continue;
        ++res.writesAttempted;
        const int rc = vrm2825WriteOcpA(static_cast<std::uint8_t>(i), parsed[i], res.resumeError);
        if (rc != 0) {
            res.error = rc;
            res.invalidControl = names[i];
            res.detail = std::string("OCP write failed for ") + names[i];
            break;
        }
    }
    if (res.error == 0 && res.resumeError != 0) {
        res.error = res.resumeError;
        res.detail = "EC resume failed after OCP write";
    }
    res.snapshot = refresh();
    if (res.error == 0 && res.snapshot.error != 0) {
        res.error = res.snapshot.error;
        res.detail = "Refresh failed after OCP write: " + res.snapshot.failedStep;
    }
    return res;
}

R8GptMbApplyResult R8GptMbController::applyVLimits(const R8GptMbVLimitEdits &edits) {
    R8GptMbApplyResult res;
    res.showsDialog = false; // pushButton_5 shows NO QMessageBox dialog!
    if (!ecSmbus_) {
        res.error = -ENODEV;
        res.detail = "Missing EC-SMBus transport";
        return res;
    }

    bool doVmax = !edits.vmax.empty();
    bool doVmin = !edits.vmin.empty();
    std::int32_t vmaxVal = 0;
    std::int32_t vminVal = 0;

    if (doVmax) {
        if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
            if (!parseStrictInt32(edits.vmax, vmaxVal, false)) {
                res.error = -EINVAL;
                res.invalidControl = "lineEdit_20";
                res.detail = "Invalid VMax value in lineEdit_20";
                return res;
            }
            vmaxVal = clampInt(vmaxVal, 0, 5100);
        } else {
            vmaxVal = static_cast<std::int32_t>(static_cast<std::uint32_t>(boardQtEditNumber(edits.vmax, false)));
        }
    }
    if (doVmin) {
        if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
            if (!parseStrictInt32(edits.vmin, vminVal, false)) {
                res.error = -EINVAL;
                res.invalidControl = "lineEdit_19";
                res.detail = "Invalid VMin value in lineEdit_19";
                return res;
            }
            vminVal = clampInt(vminVal, 0, 1550);
            if (vminVal > 1275) vminVal = 1275; // Max 8-bit 5 mV/LSB without wrap
        } else {
            vminVal = static_cast<std::int32_t>(static_cast<std::uint32_t>(boardQtEditNumber(edits.vmin, false)));
            if (vminVal > 1550) vminVal = 1550;
        }
    }

    if (doVmax) {
        ++res.writesAttempted;
        const int rc = vrm2825WriteVMaxMv(vmaxVal, res.resumeError);
        if (rc != 0) {
            res.error = rc;
            res.invalidControl = "lineEdit_20";
            res.detail = "VMax write failed";
        }
    }
    if (res.error == 0 && doVmin) {
        ++res.writesAttempted;
        const int rc = vrm2825WriteVMinMv(vminVal, res.resumeError);
        if (rc != 0) {
            res.error = rc;
            res.invalidControl = "lineEdit_19";
            res.detail = "VMin write failed";
        }
    }
    if (res.error == 0 && res.resumeError != 0) {
        res.error = res.resumeError;
        res.detail = "EC resume failed after VMax/VMin write";
    }
    res.snapshot = refresh();
    if (res.error == 0 && res.snapshot.error != 0) {
        res.error = res.snapshot.error;
        res.detail = "Refresh failed after VMax/VMin write: " + res.snapshot.failedStep;
    }
    return res;
}

// ============================================================================
// 2. nvl_mb3 Implementation (mode 3 vs mode 0)
// ============================================================================

const std::vector<const char *> &r8NvlMb3HiddenWidgetNames() {
    // Exact 13 widgets unconditionally hidden in nvl_mb3 ctor for ALL modes (Section 2.3)
    static const std::vector<const char *> kHidden{
        "label_24",    // VNN_Quiet name
        "label_25",    // VNN_Quiet value
        "label_37",    // VCCIO_Quiet name
        "label_38",    // VCCIO_Quiet value
        "lineEdit_18", // VCCIO_Quiet edit
        "lineEdit_12", // VNN_Quiet edit
        "label_39",    // VMax value
        "label_40",    // VMax name
        "label_41",    // VMin name
        "label_42",    // VMin value
        "lineEdit_19", // VMin edit
        "lineEdit_20", // VMax edit
        "pushButton_5" // VMax/VMin Apply
    };
    return kHidden;
}

const std::vector<R8NvlMb3WidgetMeta> &r8NvlMb3WidgetMetadata() {
    static const std::vector<R8NvlMb3WidgetMeta> kMeta{
        {"label_15",     "header",    "MV",           false},
        {"pushButton",   "button",    "Apply",        false},
        {"pushButton_3", "button",    "Save Profile", false},
        {"pushButton_4", "button",    "Load Profile", false},
        {"pushButton_2", "button",    "Apply",        false},
        {"line",         "divider",   "Divider 1",    false},
        {"line_2",       "divider",   "Divider 2",    false}, // Explicitly remains visible!
        // Upper grid visible rails
        {"label",        "name",      "Vcore",        false},
        {"label_8",      "value",     "Vcore",        false},
        {"lineEdit",     "edit",      "Vcore",        false},
        {"label_2",      "name",      "VCCSA",        false},
        {"label_9",      "value",     "VCCSA",        false},
        {"lineEdit_2",   "edit",      "VCCSA",        false},
        {"label_3",      "name",      "VCCIO",        false},
        {"label_10",     "value",     "VCCIO",        false},
        {"lineEdit_3",   "edit",      "VCCIO",        false},
        {"label_4",      "name",      "1.8V_CPU",     false},
        {"label_11",     "value",     "1.8V_CPU",     false},
        {"lineEdit_4",   "edit",      "1.8V_CPU",     false},
        {"label_5",      "name",      "1.8V_SOC",     false},
        {"label_12",     "value",     "1.8V_SOC",     false},
        {"lineEdit_5",   "edit",      "1.8V_SOC",     false},
        {"label_7",      "name",      "1.8V_Quiet",   false},
        {"label_13",     "value",     "1.8V_Quiet",   false},
        {"lineEdit_6",   "edit",      "1.8V_Quiet",   false},
        {"label_6",      "name",      "VNNAON",       false},
        {"label_14",     "value",     "VNNAON",       false},
        {"lineEdit_7",   "edit",      "VNNAON",       false},
        // Hidden VNN_Quiet
        {"label_24",     "name",      "VNN_Quiet",    true},
        {"label_25",     "value",     "VNN_Quiet",    true},
        {"lineEdit_12",  "edit",      "VNN_Quiet",    true},
        // MC Volt
        {"label_27",     "name",      "MC Volt",      false},
        {"label_28",     "value",     "MC Volt",      false},
        {"lineEdit_13",  "edit",      "MC Volt",      false},
        // Hidden VCCIO_Quiet
        {"label_37",     "name",      "VCCIO_Quiet",  true},
        {"label_38",     "value",     "VCCIO_Quiet",  true},
        {"lineEdit_18",  "edit",      "VCCIO_Quiet",  true},
        // Lower direct-positioned rails
        {"label_30",     "name",      "1.8V_A",       false},
        {"label_29",     "value",     "1.8V_A",       false},
        {"lineEdit_14",  "edit",      "1.8V_A",       false},
        {"label_36",     "name",      "0.85V",        false},
        {"label_35",     "value",     "0.85V",        false},
        {"lineEdit_17",  "edit",      "0.85V",        false},
        {"label_32",     "name",      "1.25V",        false},
        {"label_31",     "value",     "1.25V",        false},
        {"lineEdit_15",  "edit",      "1.25V",        false},
        {"label_33",     "name",      "GT",           false},
        {"label_34",     "value",     "GT",           false},
        {"lineEdit_16",  "edit",      "GT",           false},
        // LL / OCP / Offset block
        {"label_16",     "name",      "VCore LL",     false},
        {"label_20",     "value",     "VCore LL",     false},
        {"lineEdit_8",   "edit",      "VCore LL",     false},
        {"label_17",     "name",      "VCCSA LL",     false},
        {"label_21",     "value",     "VCCSA LL",     false},
        {"lineEdit_9",   "edit",      "VCCSA LL",     false},
        {"label_18",     "name",      "VCore OCP",    false},
        {"label_22",     "value",     "VCore OCP",    false},
        {"lineEdit_10",  "edit",      "VCore OCP",    false},
        {"label_19",     "name",      "VCCSA OCP",    false},
        {"label_23",     "value",     "VCCSA OCP",    false},
        {"lineEdit_11",  "edit",      "VCCSA OCP",    false},
        {"label_44",     "name",      "VCore Offset", false},
        {"label_43",     "value",     "VCore Offset", false},
        {"lineEdit_21",  "edit",      "VCore Offset", false},
        // Hidden VMax / VMin block
        {"label_40",     "name",      "VMax",         true},
        {"label_39",     "value",     "VMax",         true},
        {"lineEdit_20",  "edit",      "VMax",         true},
        {"label_41",     "name",      "VMin",         true},
        {"label_42",     "value",     "VMin",         true},
        {"lineEdit_19",  "edit",      "VMin",         true},
        {"pushButton_5", "button",    "Apply",        true}
    };
    return kMeta;
}

bool r8NvlMb3IsWidgetHidden(const std::string &objectName, int mode) {
    // Verified binary fact: ZERO widget-visibility delta between mode 3 and mode 0.
    (void)mode;
    for (const char *name : r8NvlMb3HiddenWidgetNames()) {
        if (objectName == name) return true;
    }
    return false;
}

const std::array<R8NvlAuxRailSpec, 9> &r8NvlAuxRailSpecs() {
    static const std::array<R8NvlAuxRailSpec, 9> kSpecs{{
        {R8NvlAuxRailId::VnnAon,       "VNNAON",     "lineEdit_7",  "label_14", 0x20, 1, 770,  true,  0,   1800, 1800, 1800},
        {R8NvlAuxRailId::Vccio,        "VCCIO",      "lineEdit_3",  "label_10", 0x20, 2, 1250, true,  0,   2300, 2300, 2200},
        {R8NvlAuxRailId::McVolt,       "MC Volt",    "lineEdit_13", "label_28", 0x20, 3, 1100, false, 0,   2370, -1,   -1},
        {R8NvlAuxRailId::Rail1v8Cpu,   "1.8V_CPU",   "lineEdit_4",  "label_11", 0x22, 1, 1800, false, 530, 3070, -1,   -1},
        {R8NvlAuxRailId::Rail1v8Quiet, "1.8V_Quiet", "lineEdit_6",  "label_13", 0x22, 2, 1800, false, 530, 3070, -1,   -1},
        {R8NvlAuxRailId::Rail1v8Soc,   "1.8V_SOC",   "lineEdit_5",  "label_12", 0x22, 3, 1800, false, 530, 3000, 3000, 3000},
        {R8NvlAuxRailId::Rail0v85,     "0.85V",      "lineEdit_17", "label_35", 0x2a, 1, 850,  false, 0,   2120, -1,   -1},
        {R8NvlAuxRailId::Rail1v8A,     "1.8V_A",     "lineEdit_14", "label_29", 0x2a, 2, 1800, false, 530, 3070, -1,   -1},
        {R8NvlAuxRailId::Rail1v25,     "1.25V",      "lineEdit_15", "label_31", 0x2a, 3, 1250, false, 0,   2520, -1,   -1}
    }};
    return kSpecs;
}

int r8NvlDecodeAuxByte(R8NvlAuxRailId id, std::uint8_t raw) {
    const auto &spec = r8NvlAuxRailSpecs()[static_cast<std::size_t>(id)];
    const int mag = static_cast<int>(raw & 0x7fu) * 10;
    if (spec.invertedSignBit) {
        return spec.baseMv + ((raw & 0x80u) ? mag : -mag);
    }
    return spec.baseMv + ((raw & 0x80u) ? -mag : mag);
}

int r8NvlDecodeLegacyBuggyVroInvertedRail(std::uint8_t raw, int baseMv) {
    // Exact original bug at 0x67f610 & 0x67f676:
    // tests ((raw & 0x7f) * 5 >> 6 != 0) i.e. (raw & 0x7f) >= 13 instead of bit 7!
    const int mag = static_cast<int>(raw & 0x7fu);
    const bool buggyPlus = (((mag * 5) >> 6) != 0);
    return baseMv + (buggyPlus ? (mag * 10) : -(mag * 10));
}

std::uint8_t r8NvlEncodeAuxMv(R8NvlAuxRailId id, int mv, R8PanelPolicy policy, bool isLoadProfile) {
    const auto &spec = r8NvlAuxRailSpecs()[static_cast<std::size_t>(id)];
    int val = mv;
    if (policy == R8PanelPolicy::SafeHardwareWrite) {
        val = clampInt(val, spec.safeMinMv, spec.safeMaxMv);
    } else {
        const int lim = isLoadProfile ? spec.legacyLoadProfileMaxMv : spec.legacyPushButtonMaxMv;
        if (lim >= 0) {
            if (id == R8NvlAuxRailId::Vccio) {
                // Unsigned comparison (ja) in ELF for VCCIO
                if (static_cast<std::uint32_t>(val) > static_cast<std::uint32_t>(lim)) val = lim;
            } else {
                if (val > lim) val = lim;
            }
        }
    }

    if (spec.invertedSignBit) {
        if (val <= spec.baseMv - 1) {
            return static_cast<std::uint8_t>(((spec.baseMv - val) / 10) & 0xff);
        }
        return static_cast<std::uint8_t>((((val - spec.baseMv) / 10) | 0x80) & 0xff);
    }
    if (val <= spec.baseMv - 1) {
        return static_cast<std::uint8_t>((((spec.baseMv - val) / 10) | 0x80) & 0xff);
    }
    return static_cast<std::uint8_t>(((val - spec.baseMv) / 10) & 0xff);
}

std::string r8NvlFormatVroCsv(const R8NvlMb3VroProfile &profile) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    for (std::size_t i = 0; i < R8NvlMb3VroProfile::kRowCount; ++i) {
        oss << profile.rows[i] << ",\n";
    }
    return oss.str();
}

R8NvlMb3VroParseResult r8NvlParseVroCsv(const std::string &csvText) {
    R8NvlMb3VroParseResult out;
    std::istringstream lines(csvText);
    lines.imbue(std::locale::classic());
    std::string line;
    std::vector<double> vals;
    std::size_t lineNo = 0;
    while (std::getline(lines, line)) {
        ++lineNo;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) {
            out.error = -EINVAL;
            out.detail = "Empty line in .vro profile at row " + std::to_string(lineNo);
            return out;
        }
        for (char &ch : line) {
            if (ch == ',') ch = ' ';
        }
        std::istringstream rowStream(line);
        rowStream.imbue(std::locale::classic());
        double v = 0.0;
        if (!(rowStream >> v) || !std::isfinite(v) || v < -2147483648.0 || v > 2147483647.0) {
            out.error = -EINVAL;
            out.detail = "Invalid or out-of-range numeric token in .vro profile at row " + std::to_string(lineNo);
            return out;
        }
        // Reject trailing non-whitespace garbage on the line
        std::string extra;
        if (rowStream >> extra) {
            out.error = -EINVAL;
            out.detail = "Unexpected extra token in .vro profile at row " + std::to_string(lineNo);
            return out;
        }
        vals.push_back(v);
    }
    out.parsedRows = vals.size();
    if (vals.size() < R8NvlMb3VroProfile::kRowCount) {
        out.error = -EINVAL;
        out.detail = "Expected at least 14 rows in .vro profile, got " + std::to_string(vals.size());
        return out;
    }
    for (std::size_t i = 0; i < R8NvlMb3VroProfile::kRowCount; ++i) {
        out.profile.rows[i] = vals[i];
    }
    return out;
}

R8NvlMb3Controller::R8NvlMb3Controller(int rawMode,
                                       R8EcTransport *ec,
                                       R8SmbusI2cTransport *nvlI2c,
                                       R8SmbusI2cTransport *mbSmb,
                                       R8SmbusI2cTransport *ecSmbus,
                                       R8PanelPolicy policy)
    : rawMode_(rawMode),
      mode_(R8NvlMb3Mode::Invalid),
      valid_(false),
      initError_(-EINVAL),
      ec_(ec),
      nvlI2c_(nvlI2c),
      mbSmb_(mbSmb),
      ecSmbus_(ecSmbus),
      policy_(policy) {
    if (rawMode == 3) {
        mode_ = R8NvlMb3Mode::NvlI2cAndMbSmb;
        if (nvlI2c_ && mbSmb_) {
            valid_ = true;
            initError_ = 0;
        } else {
            initError_ = -ENODEV;
        }
    } else if (rawMode == 0) {
        mode_ = R8NvlMb3Mode::EcSmbus;
        if (ecSmbus_) {
            valid_ = true;
            initError_ = 0;
        } else {
            initError_ = -ENODEV;
        }
    } else {
        mode_ = R8NvlMb3Mode::Invalid;
        valid_ = false;
        initError_ = -EINVAL;
    }
}

R8SmbusI2cTransport *R8NvlMb3Controller::vrmTransport() const {
    if (!valid_) return nullptr;
    return (mode_ == R8NvlMb3Mode::NvlI2cAndMbSmb) ? nvlI2c_ : ecSmbus_;
}

R8SmbusI2cTransport *R8NvlMb3Controller::auxTransport() const {
    if (!valid_) return nullptr;
    return (mode_ == R8NvlMb3Mode::NvlI2cAndMbSmb) ? mbSmb_ : ecSmbus_;
}

int R8NvlMb3Controller::initializeVrm(int *resumeErrorOut) {
    if (!valid_) return initError_;
    R8SmbusI2cTransport *bus = vrmTransport();
    if (!bus) return -ENODEV;

    int resumeErr = 0;
    int rc = 0;
    if (mode_ == R8NvlMb3Mode::EcSmbus) {
        // mode 0 runs vrm2308 init: stopec, wrbyte(0xef, 0), rdbyte(0x24), rdbyte(0x64), startec, then page 0
        R8EcArbitrationGuard guard(ec_, &resumeErr);
        if (guard.acquireError() != 0) return guard.acquireError();
        std::uint8_t dummy24 = 0;
        std::uint8_t dummy64 = 0;
        rc = bus->writeByte(kVrm3701Addr, 0xef, 0x00);
        if (rc == 0) rc = bus->readByte(kVrm3701Addr, 0x24, dummy24);
        if (rc == 0) rc = bus->readByte(kVrm3701Addr, 0x64, dummy64);
        if (rc == 0) rc = bus->writeByte(kVrm3701Addr, 0x00, 0x00);
    } else {
        // mode 3 skips vrm2308 0xef/0x24/0x64 and writes page 0 only (no stopec/startec)
        rc = bus->writeByte(kVrm3701Addr, 0x00, 0x00);
    }
    if (resumeErrorOut) *resumeErrorOut = resumeErr;
    return (rc != 0) ? rc : resumeErr;
}

int R8NvlMb3Controller::readAuxByte(std::uint8_t address, std::uint8_t command, std::uint8_t &out) {
    out = 0;
    if (!valid_) return initError_;
    R8SmbusI2cTransport *bus = auxTransport();
    if (!bus) return -ENODEV;
    return bus->readByte(address, command, out);
}

int R8NvlMb3Controller::writeAuxByte(std::uint8_t address, std::uint8_t command, std::uint8_t value) {
    if (!valid_) return initError_;
    R8SmbusI2cTransport *bus = auxTransport();
    if (!bus) return -ENODEV;
    return bus->writeByte(address, command, value);
}

int R8NvlMb3Controller::vrmSetLoopUnlocked(std::uint8_t page) {
    R8SmbusI2cTransport *bus = vrmTransport();
    if (!bus) return -ENODEV;
    int rc = bus->writeWord(kVrm3701Addr, 0xfc, 0x2454u);
    if (rc != 0) return rc;
    return bus->writeByte(kVrm3701Addr, 0x00, page);
}

int R8NvlMb3Controller::vrmReadRailMv(std::uint8_t loop, int &outMv, int &resumeErr) {
    outMv = 0;
    if (!valid_) return initError_;
    R8SmbusI2cTransport *bus = vrmTransport();
    R8EcArbitrationGuard guard(usesEcArbitration() ? ec_ : nullptr, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    int rc = vrmSetLoopUnlocked(loop);
    std::uint16_t wcf = 0;
    if (rc == 0) rc = bus->readWord(kVrm3701Addr, 0xcf, wcf);
    if (rc == 0) {
        if ((wcf & 0x0800u) == 0u) {
            outMv = 0;
        } else {
            std::uint16_t w21 = 0;
            rc = bus->readWord(kVrm3701Addr, 0x21, w21);
            if (rc == 0) outMv = 245 + 5 * static_cast<int>(w21);
        }
    }
    return rc;
}

int R8NvlMb3Controller::vrmWriteOffsetMv(std::uint8_t loop, int offsetMv, int &resumeErr) {
    if (!valid_) return initError_;
    R8SmbusI2cTransport *bus = vrmTransport();
    int scaled = offsetMv / 5;
    if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
        scaled = clampInt(scaled, -128, 127);
    }
    const std::uint8_t lowByte = static_cast<std::uint8_t>(static_cast<std::int8_t>(scaled));

    R8EcArbitrationGuard guard(usesEcArbitration() ? ec_ : nullptr, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    int rc = vrmSetLoopUnlocked(loop);
    std::uint16_t wcf = 0;
    if (rc == 0) rc = bus->readWord(kVrm3701Addr, 0xcf, wcf);
    if (rc == 0) {
        const std::uint16_t nextCf = static_cast<std::uint16_t>((wcf & 0xf700u) | lowByte);
        rc = bus->writeWord(kVrm3701Addr, 0xcf, nextCf);
    }
    return rc;
}

int R8NvlMb3Controller::vrmWriteRailMv(std::uint8_t requestedLoop, int mv, bool &loop0BugWitness, int &resumeErr) {
    if (!valid_) return initError_;
    R8SmbusI2cTransport *bus = vrmTransport();
    std::uint8_t effectiveLoop = requestedLoop;
    if (requestedLoop == 1 && policy_ == R8PanelPolicy::FaithfulElfReplay) {
        // Verified ELF bug (0x232720): wr_vcore2 aliases wr_vcore -> targets loop 0!
        effectiveLoop = 0;
        loop0BugWitness = true;
    }

    if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
        if (mv == 0) {
            // Safe auto-reset: clears bit 11 and offset without re-enabling manual override!
            return vrmWriteOffsetMv(effectiveLoop, 0, resumeErr);
        }
        if (mv < 245) return -EINVAL;
    }

    // Clear offset & bit 11 first (matching wrv -> wroff(loop, 0))
    int rc = vrmWriteOffsetMv(effectiveLoop, 0, resumeErr);
    if (rc != 0) return rc;

    R8EcArbitrationGuard guard(usesEcArbitration() ? ec_ : nullptr, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    rc = vrmSetLoopUnlocked(effectiveLoop);
    if (rc == 0 && mv != 0) {
        const std::uint16_t code = static_cast<std::uint16_t>((mv - 245) / 5);
        rc = bus->writeWord(kVrm3701Addr, 0x21, code);
    }
    std::uint16_t wcf = 0;
    if (rc == 0) rc = bus->readWord(kVrm3701Addr, 0xcf, wcf);
    if (rc == 0) {
        rc = bus->writeWord(kVrm3701Addr, 0xcf, static_cast<std::uint16_t>(wcf | 0x0800u));
    }
    return rc;
}

int R8NvlMb3Controller::vrmReadOffsetMv(int &outMv, bool &ecLeakWitness, int &resumeErr) {
    outMv = 0;
    if (!valid_) return initError_;
    R8SmbusI2cTransport *bus = vrmTransport();
    R8EcArbitrationGuard guard(usesEcArbitration() ? ec_ : nullptr, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    int rc = vrmSetLoopUnlocked(0);
    std::uint16_t wcf = 0;
    if (rc == 0) rc = bus->readWord(kVrm3701Addr, 0xcf, wcf);
    if (rc != 0) return rc;
    if ((wcf & 0x0800u) != 0u) {
        outMv = 0;
        if (usesEcArbitration() && policy_ == R8PanelPolicy::FaithfulElfReplay) {
            ecLeakWitness = true;
        }
        return 0;
    }
    if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
        // Fixed sign-extension BEFORE *5 -> full [-640, +635] mV
        outMv = static_cast<int>(static_cast<std::int8_t>(wcf & 0xffu)) * 5;
    } else {
        // Original ELF bug: multiplies uint8 by 5 then sign-extends int8 -> wraps beyond +-125 mV
        const std::uint8_t prod = static_cast<std::uint8_t>((wcf & 0xffu) * 5u);
        outMv = static_cast<int>(static_cast<std::int8_t>(prod));
    }
    return 0;
}

int R8NvlMb3Controller::vrmReadLl(std::uint8_t page, bool isVccsa, int &outLevel, int &resumeErr) {
    outLevel = 1;
    if (!valid_) return initError_;
    R8SmbusI2cTransport *bus = vrmTransport();
    R8EcArbitrationGuard guard(usesEcArbitration() ? ec_ : nullptr, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    int rc = vrmSetLoopUnlocked(page);
    std::uint16_t w02 = 0;
    if (rc == 0) rc = bus->readWord(kVrm3701Addr, 0x02, w02);
    if (rc == 0) {
        outLevel = decodeVrm3701LlLevel(w02, isVccsa ? kVrm3701Ll3Table : kVrm3701LlTable);
    }
    return rc;
}

int R8NvlMb3Controller::vrmWriteLl(std::uint8_t page, bool isVccsa, int level, int &resumeErr) {
    if (!valid_) return initError_;
    if (level < 1 || (policy_ == R8PanelPolicy::SafeHardwareWrite && level > 7)) {
        return -EINVAL; // Prevents original lvl <= 0 negative index OOB read!
    }
    const std::size_t idx = static_cast<std::size_t>(clampInt(level - 1, 0, 6));
    const std::uint16_t w02 = isVccsa ? kVrm3701Ll3Table[idx] : kVrm3701LlTable[idx];
    const std::uint32_t d01 = isVccsa ? kVrm3701Ll3DwordTable[idx] : kVrm3701LlDwordTable[idx];

    R8SmbusI2cTransport *bus = vrmTransport();
    R8EcArbitrationGuard guard(usesEcArbitration() ? ec_ : nullptr, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    int rc = vrmSetLoopUnlocked(page);
    if (rc == 0) rc = bus->writeWord(kVrm3701Addr, 0x02, w02);
    if (rc == 0) {
        const std::uint8_t cmd[1] = {0x01};
        const std::uint8_t payload[4] = {
            static_cast<std::uint8_t>(d01 & 0xffu),
            static_cast<std::uint8_t>((d01 >> 8) & 0xffu),
            static_cast<std::uint8_t>((d01 >> 16) & 0xffu),
            static_cast<std::uint8_t>((d01 >> 24) & 0xffu)
        };
        rc = bus->writeBlock(kVrm3701Addr, cmd, 1, payload, 4);
    }
    return rc;
}

int R8NvlMb3Controller::vrmReadOcpA(std::uint8_t page, int &outA, int &resumeErr) {
    outA = 0;
    if (!valid_) return initError_;
    R8SmbusI2cTransport *bus = vrmTransport();
    R8EcArbitrationGuard guard(usesEcArbitration() ? ec_ : nullptr, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    int rc = vrmSetLoopUnlocked(page);
    std::uint8_t b64 = 0;
    if (rc == 0) rc = bus->readByte(kVrm3701Addr, 0x64, b64);
    if (rc == 0) outA = static_cast<int>(b64) * 4;
    return rc;
}

int R8NvlMb3Controller::vrmWriteOcpA(std::uint8_t page, int amps, int &resumeErr) {
    if (!valid_) return initError_;
    if (policy_ == R8PanelPolicy::SafeHardwareWrite && amps < 0) return -EINVAL;
    double scaled = static_cast<double>(amps) * 0.25;
    if (scaled > 255.0) scaled = 255.0;
    if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
        if (scaled < 0.0) scaled = 0.0;
    } else if (scaled < -2147483648.0) {
        scaled = -2147483648.0;
    }
    const int raw = static_cast<int>(scaled);

    R8SmbusI2cTransport *bus = vrmTransport();
    R8EcArbitrationGuard guard(usesEcArbitration() ? ec_ : nullptr, &resumeErr);
    if (guard.acquireError() != 0) return guard.acquireError();

    int rc = vrmSetLoopUnlocked(page);
    if (rc == 0) rc = bus->writeByte(kVrm3701Addr, 0x64, static_cast<std::uint8_t>(raw & 0xff));
    return rc;
}

R8NvlMb3Snapshot R8NvlMb3Controller::refresh() {
    R8NvlMb3Snapshot snap;
    snap.rawMode = rawMode_;
    snap.mode = mode_;
    if (!valid_) {
        snap.error = initError_;
        snap.failedStep = "invalid_mode";
        return snap;
    }

    // Phase 1: 8 VRM reads in exact original order (Section 2.7)
    int rc = 0;
    const auto recErr = [&](int r, const char *step) {
        if (r != 0 && snap.error == 0) {
            snap.error = r;
            snap.failedStep = step;
        }
    };

    rc = vrmReadRailMv(2, snap.vccsaMv, snap.resumeError);    recErr(rc, "vrm.rd_vcore3");
    if (snap.error == 0) { rc = vrmReadRailMv(0, snap.vcoreMv, snap.resumeError); recErr(rc, "vrm.rd_vcore"); }
    if (snap.error == 0) { rc = vrmReadRailMv(1, snap.gtMv, snap.resumeError); recErr(rc, "vrm.rd_vcore2"); }
    if (snap.error == 0) { rc = vrmReadOffsetMv(snap.vcoreOffsetMv, snap.rdoffEcStopLeakWitnessed, snap.resumeError); recErr(rc, "vrm.rd_offset"); }
    if (snap.error == 0) { rc = vrmReadLl(0x51, false, snap.vcoreLl, snap.resumeError); recErr(rc, "vrm.rd_ll"); }
    if (snap.error == 0) { rc = vrmReadLl(0x55, true, snap.vccsaLl, snap.resumeError); recErr(rc, "vrm.rd_ll3"); }
    if (snap.error == 0) { rc = vrmReadOcpA(0x52, snap.vcoreOcpA, snap.resumeError); recErr(rc, "vrm.rd_ocp1"); }
    if (snap.error == 0) { rc = vrmReadOcpA(0x56, snap.vccsaOcpA, snap.resumeError); recErr(rc, "vrm.rd_ocp3"); }

    // Phase 2: 9 aux byte reads in exact original order (Section 2.7):
    // (0x20,1), (0x20,3), (0x20,2), (0x22,3), (0x22,1), (0x22,2), (0x2a,2), (0x2a,1), (0x2a,3)
    static const std::array<R8NvlAuxRailId, 9> kReadOrder{{
        R8NvlAuxRailId::VnnAon,
        R8NvlAuxRailId::McVolt,
        R8NvlAuxRailId::Vccio,
        R8NvlAuxRailId::Rail1v8Soc,
        R8NvlAuxRailId::Rail1v8Cpu,
        R8NvlAuxRailId::Rail1v8Quiet,
        R8NvlAuxRailId::Rail1v8A,
        R8NvlAuxRailId::Rail0v85,
        R8NvlAuxRailId::Rail1v25
    }};
    const auto &specs = r8NvlAuxRailSpecs();
    for (const auto id : kReadOrder) {
        const std::size_t idx = static_cast<std::size_t>(id);
        std::uint8_t b = 0;
        const int auxRc = readAuxByte(specs[idx].address, specs[idx].command, b);
        snap.auxErrors[idx] = auxRc;
        if (auxRc == 0) {
            snap.auxRaw[idx] = b;
            snap.auxMv[idx] = r8NvlDecodeAuxByte(id, b);
        } else {
            snap.auxRaw[idx] = 0;
            snap.auxMv[idx] = 0;
            recErr(auxRc, specs[idx].name);
        }
    }

    if (snap.resumeError != 0 && snap.error == 0) {
        snap.error = snap.resumeError;
        snap.failedStep = "startEc";
    }

    // Phase 3: Exact 19-label output sequence (Section 2.7)
    const auto auxText = [&](R8NvlAuxRailId id) -> std::string {
        const std::size_t idx = static_cast<std::size_t>(id);
        return (snap.auxErrors[idx] == 0) ? std::to_string(snap.auxMv[idx]) : std::string("ERR");
    };
    const auto auxErr = [&](R8NvlAuxRailId id) -> bool {
        return snap.auxErrors[static_cast<std::size_t>(id)] != 0;
    };
    const bool vrmErr = (snap.error != 0 && snap.failedStep.compare(0, 4, "vrm.") == 0);
    const auto vrmText = [&](int v) -> std::string {
        return vrmErr ? std::string("ERR") : std::to_string(v);
    };

    snap.labels = {
        {"label_8",  "Vcore",        vrmText(snap.vcoreMv),                   false, vrmErr},
        {"label_9",  "VCCSA",        vrmText(snap.vccsaMv),                   false, vrmErr},
        {"label_10", "VCCIO",        auxText(R8NvlAuxRailId::Vccio),          false, auxErr(R8NvlAuxRailId::Vccio)},
        {"label_11", "1.8V_CPU",     auxText(R8NvlAuxRailId::Rail1v8Cpu),     false, auxErr(R8NvlAuxRailId::Rail1v8Cpu)},
        {"label_12", "1.8V_SOC",     auxText(R8NvlAuxRailId::Rail1v8Soc),     false, auxErr(R8NvlAuxRailId::Rail1v8Soc)},
        {"label_13", "1.8V_Quiet",   auxText(R8NvlAuxRailId::Rail1v8Quiet),   false, auxErr(R8NvlAuxRailId::Rail1v8Quiet)},
        {"label_14", "VNNAON",       auxText(R8NvlAuxRailId::VnnAon),         false, auxErr(R8NvlAuxRailId::VnnAon)},
        {"label_25", "VNN_Quiet",    "770",                                   true,  false},
        {"label_28", "MC Volt",      auxText(R8NvlAuxRailId::McVolt),         false, auxErr(R8NvlAuxRailId::McVolt)},
        {"label_29", "1.8V_A",       auxText(R8NvlAuxRailId::Rail1v8A),       false, auxErr(R8NvlAuxRailId::Rail1v8A)},
        {"label_35", "0.85V",        auxText(R8NvlAuxRailId::Rail0v85),       false, auxErr(R8NvlAuxRailId::Rail0v85)},
        {"label_31", "1.25V",        auxText(R8NvlAuxRailId::Rail1v25),       false, auxErr(R8NvlAuxRailId::Rail1v25)},
        {"label_38", "VCCIO_Quiet",  "1250",                                  true,  false},
        {"label_20", "VCore LL",     vrmText(snap.vcoreLl),                   false, vrmErr},
        {"label_21", "VCCSA LL",     vrmText(snap.vccsaLl),                   false, vrmErr},
        {"label_22", "VCore OCP",    vrmText(snap.vcoreOcpA),                 false, vrmErr},
        {"label_23", "VCCSA OCP",    vrmText(snap.vccsaOcpA),                 false, vrmErr},
        {"label_34", "GT",           vrmText(snap.gtMv),                      false, vrmErr},
        {"label_43", "VCore Offset", vrmText(snap.vcoreOffsetMv),             false, vrmErr}
    };
    return snap;
}

R8NvlMb3ApplyResult R8NvlMb3Controller::applyVoltages(const R8NvlMb3VoltageEdits &edits) {
    R8NvlMb3ApplyResult res;
    res.showsDialog = true;
    res.dialogTitle = "Write";
    res.dialogText = "Applied!";
    if (!valid_) {
        res.error = initError_;
        res.detail = "Invalid nvl_mb3 mode or missing transport";
        return res;
    }

    struct Entry {
        const char *control;
        const std::string *text;
        bool isVrm;
        std::uint8_t vrmLoop;
        int vrmMaxMv;
        R8NvlAuxRailId auxId;
    };
    // Exact execution order from Section 2.8.1 (hidden lineEdit_12 & lineEdit_18 are dead reads)
    const std::array<Entry, 12> entries{{
        {"lineEdit",    &edits.vcore,        true,  0, 2400, R8NvlAuxRailId::Count},
        {"lineEdit_16", &edits.gt,           true,  1, 2000, R8NvlAuxRailId::Count},
        {"lineEdit_2",  &edits.vccsa,        true,  2, 2000, R8NvlAuxRailId::Count},
        {"lineEdit_3",  &edits.vccio,        false, 0, 0,    R8NvlAuxRailId::Vccio},
        {"lineEdit_4",  &edits.rail1v8Cpu,   false, 0, 0,    R8NvlAuxRailId::Rail1v8Cpu},
        {"lineEdit_5",  &edits.rail1v8Soc,   false, 0, 0,    R8NvlAuxRailId::Rail1v8Soc},
        {"lineEdit_6",  &edits.rail1v8Quiet, false, 0, 0,    R8NvlAuxRailId::Rail1v8Quiet},
        {"lineEdit_7",  &edits.vnnaon,       false, 0, 0,    R8NvlAuxRailId::VnnAon},
        {"lineEdit_13", &edits.mcVolt,       false, 0, 0,    R8NvlAuxRailId::McVolt},
        {"lineEdit_14", &edits.rail1v8A,     false, 0, 0,    R8NvlAuxRailId::Rail1v8A},
        {"lineEdit_17", &edits.rail0v85,     false, 0, 0,    R8NvlAuxRailId::Rail0v85},
        {"lineEdit_15", &edits.rail1v25,     false, 0, 0,    R8NvlAuxRailId::Rail1v25}
    }};

    std::array<bool, 12> active{};
    std::array<std::int32_t, 12> parsed{};
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].text->empty()) continue;
        active[i] = true;
        if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
            std::int32_t val = 0;
            if (!parseStrictInt32(*entries[i].text, val, false)) {
                res.error = -EINVAL;
                res.invalidControl = entries[i].control;
                res.detail = std::string("Invalid voltage value in ") + entries[i].control;
                return res;
            }
            if (entries[i].isVrm) {
                if (val != 0 && val < 245) {
                    res.error = -EINVAL;
                    res.invalidControl = entries[i].control;
                    res.detail = std::string("Voltage below VRM3701 245 mV minimum in ") + entries[i].control;
                    return res;
                }
                if (val > entries[i].vrmMaxMv) val = entries[i].vrmMaxMv;
            }
            parsed[i] = val;
        } else {
            std::int32_t s = static_cast<std::int32_t>(static_cast<std::uint32_t>(boardQtEditNumber(*entries[i].text, false)));
            if (entries[i].isVrm && s > entries[i].vrmMaxMv) s = entries[i].vrmMaxMv;
            parsed[i] = s;
        }
    }

    const auto &auxSpecs = r8NvlAuxRailSpecs();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (!active[i]) continue;
        ++res.writesAttempted;
        int rc = 0;
        if (entries[i].isVrm) {
            if (parsed[i] == 0) {
                if (entries[i].vrmLoop == 0 || policy_ == R8PanelPolicy::SafeHardwareWrite) {
                    rc = vrmWriteOffsetMv(entries[i].vrmLoop, 0, res.resumeError);
                } else {
                    // FaithfulElfReplay: GT/VCCSA v == 0 calls wr_offset{2,3}(0) THEN wr_vcore{2,3}(0)!
                    res.legacyZeroAutoOverrideBugWitnessed = true;
                    rc = vrmWriteOffsetMv(entries[i].vrmLoop, 0, res.resumeError);
                    if (rc == 0) {
                        rc = vrmWriteRailMv(entries[i].vrmLoop, 0, res.legacyGtLoop0BugWitnessed, res.resumeError);
                    }
                }
            } else {
                rc = vrmWriteRailMv(entries[i].vrmLoop, parsed[i], res.legacyGtLoop0BugWitnessed, res.resumeError);
            }
        } else {
            const auto &spec = auxSpecs[static_cast<std::size_t>(entries[i].auxId)];
            const std::uint8_t encoded = r8NvlEncodeAuxMv(entries[i].auxId, parsed[i], policy_, false);
            rc = writeAuxByte(spec.address, spec.command, encoded);
        }
        if (rc != 0) {
            res.error = rc;
            res.invalidControl = entries[i].control;
            res.detail = std::string("Hardware write failed for ") + entries[i].control;
            break;
        }
    }

    if (res.error == 0 && res.resumeError != 0) {
        res.error = res.resumeError;
        res.detail = "EC resume failed after voltage write";
    }
    res.snapshot = refresh();
    if (res.error == 0 && res.snapshot.error != 0) {
        res.error = res.snapshot.error;
        res.detail = "Refresh failed after voltage write: " + res.snapshot.failedStep;
    }
    return res;
}

R8NvlMb3ApplyResult R8NvlMb3Controller::applyTuning(const R8NvlMb3TuningEdits &edits) {
    R8NvlMb3ApplyResult res;
    res.showsDialog = true;
    res.dialogTitle = "Write";
    res.dialogText = "Applied!";
    if (!valid_) {
        res.error = initError_;
        res.detail = "Invalid nvl_mb3 mode or missing transport";
        return res;
    }

    struct Field {
        const char *control;
        const std::string *text;
        bool signedAllowed;
        bool isLl;
    };
    const std::array<Field, 5> fields{{
        {"lineEdit_21", &edits.vcoreOffset, true,  false},
        {"lineEdit_8",  &edits.vcoreLl,     false, true},
        {"lineEdit_9",  &edits.vccsaLl,     false, true},
        {"lineEdit_10", &edits.vcoreOcp,    false, false},
        {"lineEdit_11", &edits.vccsaOcp,    false, false}
    }};
    std::array<bool, 5> active{};
    std::array<std::int32_t, 5> parsed{};

    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (fields[i].text->empty()) continue;
        active[i] = true;
        if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
            std::int32_t v = 0;
            if (!parseStrictInt32(*fields[i].text, v, fields[i].signedAllowed)) {
                res.error = -EINVAL;
                res.invalidControl = fields[i].control;
                res.detail = std::string("Invalid tuning value in ") + fields[i].control;
                return res;
            }
            if (fields[i].isLl && (v < 1 || v > 7)) {
                res.error = -EINVAL;
                res.invalidControl = fields[i].control;
                res.detail = std::string("Loadline level must be 1..7 in ") + fields[i].control;
                return res;
            }
            parsed[i] = v;
        } else {
            parsed[i] = static_cast<std::int32_t>(boardQtEditNumber(*fields[i].text, fields[i].signedAllowed));
        }
    }

    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (!active[i]) continue;
        ++res.writesAttempted;
        int rc = 0;
        switch (i) {
        case 0: rc = vrmWriteOffsetMv(0, parsed[i], res.resumeError); break;
        case 1: rc = vrmWriteLl(0x51, false, parsed[i], res.resumeError); break;
        case 2: rc = vrmWriteLl(0x55, true, parsed[i], res.resumeError); break;
        case 3: rc = vrmWriteOcpA(0x52, parsed[i], res.resumeError); break;
        case 4: rc = vrmWriteOcpA(0x56, parsed[i], res.resumeError); break;
        default: break;
        }
        if (rc != 0) {
            res.error = rc;
            res.invalidControl = fields[i].control;
            res.detail = std::string("Hardware write failed for ") + fields[i].control;
            break;
        }
    }

    if (res.error == 0 && res.resumeError != 0) {
        res.error = res.resumeError;
        res.detail = "EC resume failed after tuning write";
    }
    res.snapshot = refresh();
    if (res.error == 0 && res.snapshot.error != 0) {
        res.error = res.snapshot.error;
        res.detail = "Refresh failed after tuning write: " + res.snapshot.failedStep;
    }
    return res;
}

int R8NvlMb3Controller::saveProfileCsv(std::string &outCsv, std::string *detailOut) {
    outCsv.clear();
    if (!valid_) {
        if (detailOut) *detailOut = "Invalid nvl_mb3 mode or missing transport";
        return initError_;
    }
    const R8NvlMb3Snapshot snap = refresh();
    if (snap.error != 0) {
        if (detailOut) *detailOut = "Hardware read failed while saving .vro profile: " + snap.failedStep;
        return snap.error;
    }

    R8NvlMb3VroProfile prof;
    const auto auxVal = [&](R8NvlAuxRailId id) -> double {
        const std::size_t idx = static_cast<std::size_t>(id);
        if (policy_ == R8PanelPolicy::FaithfulElfReplay &&
            (id == R8NvlAuxRailId::VnnAon || id == R8NvlAuxRailId::Vccio)) {
            return static_cast<double>(r8NvlDecodeLegacyBuggyVroInvertedRail(
                snap.auxRaw[idx], r8NvlAuxRailSpecs()[idx].baseMv));
        }
        return static_cast<double>(snap.auxMv[idx]);
    };

    // Exact 14-row schema (Section 2.8.3)
    prof.rows[0]  = static_cast<double>(snap.vcoreMv);
    prof.rows[1]  = static_cast<double>(snap.vccsaMv);
    prof.rows[2]  = auxVal(R8NvlAuxRailId::VnnAon);
    prof.rows[3]  = 770.0;  // hidden VNN_Quiet placeholder
    prof.rows[4]  = static_cast<double>(snap.vcoreLl);
    prof.rows[5]  = auxVal(R8NvlAuxRailId::Vccio);
    prof.rows[6]  = auxVal(R8NvlAuxRailId::Rail1v8Cpu);
    prof.rows[7]  = auxVal(R8NvlAuxRailId::Rail1v8Soc);
    prof.rows[8]  = 1800.0; // legacy rail placeholder
    prof.rows[9]  = auxVal(R8NvlAuxRailId::Rail1v8Quiet);
    prof.rows[10] = auxVal(R8NvlAuxRailId::McVolt);
    prof.rows[11] = auxVal(R8NvlAuxRailId::Rail1v8A);
    prof.rows[12] = auxVal(R8NvlAuxRailId::Rail0v85);
    prof.rows[13] = 1250.0; // hidden VCCIO_Quiet placeholder

    outCsv = r8NvlFormatVroCsv(prof);
    if (detailOut) *detailOut = "Saved 14-row .vro profile";
    return 0;
}

R8NvlMb3ApplyResult R8NvlMb3Controller::loadProfileCsv(const std::string &csvText) {
    R8NvlMb3ApplyResult res;
    res.showsDialog = true;
    res.dialogTitle = "Profile";
    res.dialogText = "Applied!";
    if (!valid_) {
        res.error = initError_;
        res.detail = "Invalid nvl_mb3 mode or missing transport";
        return res;
    }

    const R8NvlMb3VroParseResult parsed = r8NvlParseVroCsv(csvText);
    if (parsed.error != 0) {
        res.error = parsed.error;
        res.detail = parsed.detail;
        res.legacyOutOfRangePrevented = true;
        res.dialogTitle = "Error";
        res.dialogText = "Profile not loaded";
        return res;
    }

    const auto &rows = parsed.profile.rows;
    int vcoreMv = static_cast<int>(rows[0]);
    int vccsaMv = static_cast<int>(rows[1]);
    int vcoreLl = static_cast<int>(rows[4]);

    if (policy_ == R8PanelPolicy::SafeHardwareWrite) {
        if ((vcoreMv != 0 && vcoreMv < 245) || (vccsaMv != 0 && vccsaMv < 245)) {
            res.error = -EINVAL;
            res.detail = "Profile Vcore/VCCSA below 245 mV minimum";
            res.dialogTitle = "Error";
            res.dialogText = "Profile not loaded";
            return res;
        }
        if (vcoreMv > 2400) vcoreMv = 2400;
        if (vccsaMv > 2000) vccsaMv = 2000;
        if (vcoreLl < 1 || vcoreLl > 7) {
            res.error = -EINVAL;
            res.detail = "Profile VCore LL must be 1..7";
            res.dialogTitle = "Error";
            res.dialogText = "Profile not loaded";
            return res;
        }
    }

    // Exact load execution order (Section 2.8.3):
    // row 1 (VCCSA) -> row 0 (Vcore) -> row 4 (VCore LL) -> row 2 (VNNAON) ->
    // [row 3 discarded] -> row 5 (VCCIO) -> row 6 (1.8V_CPU) -> row 7 (1.8V_SOC) ->
    // [row 8 discarded] -> row 9 (1.8V_Quiet) -> row 10 (MC Volt) -> row 11 (1.8V_A) ->
    // row 12 (0.85V) -> [row 13 discarded]
    int rc = 0;
    const auto writeAuxRow = [&](R8NvlAuxRailId id, std::size_t rowIdx) -> int {
        const auto &spec = r8NvlAuxRailSpecs()[static_cast<std::size_t>(id)];
        const std::uint8_t enc = r8NvlEncodeAuxMv(id, static_cast<int>(rows[rowIdx]), policy_, true);
        ++res.writesAttempted;
        return writeAuxByte(spec.address, spec.command, enc);
    };

    ++res.writesAttempted;
    rc = vrmWriteRailMv(2, vccsaMv, res.legacyGtLoop0BugWitnessed, res.resumeError);
    if (rc == 0) {
        ++res.writesAttempted;
        rc = vrmWriteRailMv(0, vcoreMv, res.legacyGtLoop0BugWitnessed, res.resumeError);
    }
    if (rc == 0) {
        ++res.writesAttempted;
        rc = vrmWriteLl(0x51, false, vcoreLl, res.resumeError);
    }
    if (rc == 0) rc = writeAuxRow(R8NvlAuxRailId::VnnAon, 2);
    if (rc == 0) rc = writeAuxRow(R8NvlAuxRailId::Vccio, 5);
    if (rc == 0) rc = writeAuxRow(R8NvlAuxRailId::Rail1v8Cpu, 6);
    if (rc == 0) rc = writeAuxRow(R8NvlAuxRailId::Rail1v8Soc, 7);
    if (rc == 0) rc = writeAuxRow(R8NvlAuxRailId::Rail1v8Quiet, 9);
    if (rc == 0) rc = writeAuxRow(R8NvlAuxRailId::McVolt, 10);
    if (rc == 0) rc = writeAuxRow(R8NvlAuxRailId::Rail1v8A, 11);
    if (rc == 0) rc = writeAuxRow(R8NvlAuxRailId::Rail0v85, 12);

    if (rc != 0) {
        res.error = rc;
        res.detail = "Hardware write failed during .vro profile load";
    } else if (res.resumeError != 0) {
        res.error = res.resumeError;
        res.detail = "EC resume failed during .vro profile load";
    }
    res.snapshot = refresh();
    if (res.error == 0 && res.snapshot.error != 0) {
        res.error = res.snapshot.error;
        res.detail = "Refresh failed after .vro profile load: " + res.snapshot.failedStep;
    }
    return res;
}

int R8NvlMb3Controller::onPushButton5NoOp() const {
    return 0;
}

// ============================================================================
// 3. NVLPressureChart ("Mount Compass") + Old PressureChart Compat
// ============================================================================

R8RgbColor r8PressureWarmthBaseColor(int value, bool nvlMode) {
    static const R8RgbColor kC0{0, 0, 255};
    static const R8RgbColor kC1{0, 170, 255};
    static const R8RgbColor kC2{240, 144, 153};
    static const R8RgbColor kC3{255, 0, 0};

    if (value <= 0) return kC0;
    if (value > 100) return kC3;

    const auto lerp = [](const R8RgbColor &a, const R8RgbColor &b, double t) -> R8RgbColor {
        const auto ch = [t](std::uint8_t x, std::uint8_t y) -> std::uint8_t {
            // Real ELF NVLPressureChartWidget::warmthColor (0x665856/73/90):
            // cvttsd2si after addsd: int(double(x) + double(y - x) * t).
            const int v = static_cast<int>(
                static_cast<double>(x) +
                static_cast<double>(static_cast<int>(y) - static_cast<int>(x)) * t);
            return static_cast<std::uint8_t>(clampInt(v, 0, 255));
        };
        return R8RgbColor{ch(a.r, b.r), ch(a.g, b.g), ch(a.b, b.b)};
    };

    if (nvlMode) {
        if (value < 25) return lerp(kC0, kC1, static_cast<double>(value) / 25.0);
        if (value < 75) return lerp(kC1, kC2, static_cast<double>(value - 25) / 50.0);
        return lerp(kC2, kC3, static_cast<double>(value - 75) / 25.0);
    }
    // Old PressureChartWidget breakpoints: 0 / 24 / 64 / 100
    if (value < 24) return lerp(kC0, kC1, static_cast<double>(value) / 24.0);
    if (value < 64) return lerp(kC1, kC2, static_cast<double>(value - 24) / 40.0);
    return lerp(kC2, kC3, static_cast<double>(value - 64) / 36.0);
}

R8RgbColor r8PressureWarmthColor(int value, bool nvlMode) {
    return qt5LighterColor(r8PressureWarmthBaseColor(value, nvlMode), 108);
}

const std::array<const char *, 8> &r8NvlPressureSensorNames() {
    static const std::array<const char *, 8> kNames{{
        "Inner_NW", "Inner_NE", "Inner_SW", "Inner_SE",
        "Outer_NW", "Outer_NE", "Outer_SW", "Outer_SE"
    }};
    return kNames;
}

const std::array<std::uint8_t, 8> &r8NvlPressureEcOffsets() {
    static const std::array<std::uint8_t, 8> kOffsets{{
        0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12
    }};
    return kOffsets;
}

const std::array<R8PressureRefLine, 5> &r8NvlPressureRefLines() {
    // Verified raw-ELF strings from drawForeground (0x665060) per #57 audit:
    // left-aligned white bold labels without '%' prefix.
    static const std::array<R8PressureRefLine, 5> kLines{{
        {100, "Max Tight"},
        {75,  "High"},
        {50,  "Mid"},
        {25,  "Low"},
        {3,   "Loose"}
    }};
    return kLines;
}

const std::array<R8PressureGradientStop, 5> &r8NvlPressureGradientStops(R8PanelPolicy policy) {
    // SafeHardwareWrite fixes the original duplicate 0.25 stop bug with distinct stops.
    static const std::array<R8PressureGradientStop, 5> kSafeStops{{
        {0.00, {255, 0,   0}},
        {0.25, {240, 144, 153}},
        {0.50, {120, 157, 204}},
        {0.75, {0,   170, 255}},
        {1.00, {0,   0,   255}}
    }};
    // FaithfulElfReplay preserves the observed duplicate 0.25 stop from resizeEvent (0x6685f0).
    static const std::array<R8PressureGradientStop, 5> kLegacyStops{{
        {0.00, {255, 0,   0}},
        {0.25, {240, 144, 153}},
        {0.25, {255, 85,  85}},
        {0.75, {0,   170, 255}},
        {1.00, {0,   0,   255}}
    }};
    return (policy == R8PanelPolicy::SafeHardwareWrite) ? kSafeStops : kLegacyStops;
}

R8NvlPressureEngine::R8NvlPressureEngine(std::uint64_t staleTimeoutUs)
    : staleTimeoutUs_(staleTimeoutUs) {}

bool R8NvlPressureEngine::onSample(int index, int rawPercent, std::uint64_t timestampUs) {
    // Bounds-checked for all 8 sensors (fixes original size-4 displayValues OOB on idx >= 4!)
    if (index < 0 || index >= 8) return false;
    rawBuffer_[static_cast<std::size_t>(index)] = rawPercent;
    if (index != 7) return false;

    for (std::size_t i = 0; i < 8; ++i) {
        const int v = rawBuffer_[i];
        frame_.barValues[i] = v;
        frame_.displayValues[i] = v;
        frame_.valid[i] = true;
        frame_.colors[i] = r8PressureWarmthColor(v, true);
    }
    frame_.stale = false;
    frame_.lastError = 0;
    ++frame_.flushCount;
    frame_.lastFlushUs = timestampUs;
    hasEverFlushed_ = true;
    consecutiveErrors_ = 0;
    return true;
}

void R8NvlPressureEngine::clearStaleValues(int errorCode) {
    for (std::size_t i = 0; i < 8; ++i) {
        frame_.barValues[i] = 0;
        frame_.displayValues[i] = 0;
        frame_.valid[i] = false;
        frame_.colors[i] = r8PressureWarmthColor(0, true);
    }
    frame_.stale = true;
    frame_.lastError = errorCode;
}

bool R8NvlPressureEngine::checkStale(std::uint64_t nowUs) {
    if (!hasEverFlushed_ || staleTimeoutUs_ == 0) return frame_.stale;
    if (nowUs >= frame_.lastFlushUs && (nowUs - frame_.lastFlushUs) >= staleTimeoutUs_) {
        if (!frame_.stale) {
            clearStaleValues(-ETIMEDOUT);
        }
        return true;
    }
    return frame_.stale;
}

bool r8NvlPressureIsUnpopulatedSentinel(const std::uint8_t raw[8]) {
    if (!raw) return false;
    for (std::size_t i = 0; i < 8; ++i) {
        if (raw[i] != 0xFFu) return false;
    }
    return true;
}

int R8NvlPressureEngine::pollOnce(R8EcTransport &ec,
                                  R8Clock &clock,
                                  const std::atomic<bool> *cancel,
                                  const std::function<void(int, int)> &onDone) {
    const auto &offsets = r8NvlPressureEcOffsets();
    std::uint8_t rawBytes[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    for (std::size_t i = 0; i < 8; ++i) {
        if (cancel && cancel->load()) return -ECANCELED;
        std::uint8_t raw = 0;
        const int rc = ec.readEcRamByte(kEcBank, offsets[i], raw);
        if (rc != 0) {
            ++consecutiveErrors_;
            clearStaleValues(rc);
            return rc;
        }
        rawBytes[i] = raw;
    }
    if (r8NvlPressureIsUnpopulatedSentinel(rawBytes)) {
        ++consecutiveErrors_;
        clearStaleValues(-ENODEV);
        return -ENODEV;
    }
    for (std::size_t i = 0; i < 8; ++i) {
        const int val = static_cast<int>(rawBytes[i]);
        if (onDone) onDone(static_cast<int>(i), val);
        onSample(static_cast<int>(i), val, clock.nowUs());
    }
    return 0;
}

int R8NvlPressureEngine::waitPollInterval(R8Clock &clock,
                                          const std::atomic<bool> *cancel,
                                          std::uint32_t intervalUs,
                                          std::uint32_t sliceUs) const {
    if (sliceUs == 0) sliceUs = intervalUs;
    std::uint32_t remaining = intervalUs;
    while (remaining > 0) {
        if (cancel && cancel->load()) return -ECANCELED;
        const std::uint32_t step = (remaining < sliceUs) ? remaining : sliceUs;
        const int rc = clock.delayUs(step);
        if (rc != 0) return rc;
        remaining -= step;
    }
    return (cancel && cancel->load()) ? -ECANCELED : 0;
}

const std::array<const char *, 4> &r8OldForceSensorNames() {
    static const std::array<const char *, 4> kNames{{"NW", "NE", "SW", "SE"}};
    return kNames;
}

const std::array<R8PressureRefLine, 5> &r8OldForcePressureRefLines() {
    // Verified raw-ELF strings from old PressureChartView::drawForeground (0x4f0260) per #59:
    static const std::array<R8PressureRefLine, 5> kLines{{
        {100, "Max Tight"},
        {64,  "Optimal-High"},
        {44,  "Optimal"},
        {24,  "Optimal-Low"},
        {5,   "Loose"}
    }};
    return kLines;
}

R8OldForceCornerReading r8OldForceDecodeRaw16(std::size_t cornerIndex,
                                              std::uint16_t raw16,
                                              R8PanelPolicy policy) {
    R8OldForceCornerReading r;
    const auto &names = r8OldForceSensorNames();
    r.name = (cornerIndex < 4) ? names[cornerIndex] : "";
    r.raw16 = raw16;

    // Raw 16-bit big-endian * 3225 uV/LSB, clamped to [2400000, 3200000] uV
    std::int64_t uV = static_cast<std::int64_t>(raw16) * 3225LL;
    if (uV < 2400000LL) uV = 2400000LL;
    if (uV > 3200000LL) uV = 3200000LL;
    r.microvolts = uV;
    r.millivolts = static_cast<int>(uV / 1000LL);

    // Verified raw-ELF quadratic constant 0x4a2efe44fe5 == 5097855930341LL (#57 audit)
    const std::uint64_t uV2 = static_cast<std::uint64_t>(uV) * static_cast<std::uint64_t>(uV);
    const std::int64_t quadTerm = static_cast<std::int64_t>((uV2 * 533325ULL) / 1000000ULL);
    const std::int64_t numer = quadTerm - 3298000LL * uV + 5097855930341LL;
    const std::int64_t rawGf = numer / 520000LL;
    r.rawGfPerCm2 = static_cast<int>(rawGf);
    if (policy == R8PanelPolicy::SafeHardwareWrite) {
        r.gfPerCm2 = (rawGf < 0) ? 0 : static_cast<int>(rawGf);
    } else {
        // Verified #57: original 0x4bf64c..0x4bf66a has no max(0, ...) clamp
        r.gfPerCm2 = r.rawGfPerCm2;
    }

    r.barPercent = static_cast<int>(
        100.0 - (static_cast<double>(static_cast<float>(r.millivolts)) - 2400.0) * 0.125);
    r.color = r8PressureWarmthColor(r.barPercent, false);
    return r;
}

R8OldForceSensorSnapshot r8OldForceReadSnapshot(R8EcTransport &ec, R8PanelPolicy policy) {
    R8OldForceSensorSnapshot snap;
    // Exact bank 3 big-endian register pairs: {0x00/01, 0x02/03, 0x0c/0d, 0x26/27}
    static const std::array<std::uint8_t, 4> kHiOffsets{{0x00, 0x02, 0x0c, 0x26}};
    std::array<std::uint16_t, 4> rawWords{{0, 0, 0, 0}};
    bool allFloating = true;
    for (std::size_t i = 0; i < 4; ++i) {
        std::uint8_t hi = 0;
        std::uint8_t lo = 0;
        int rc = ec.readEcRamByte(3, kHiOffsets[i], hi);
        if (rc == 0) rc = ec.readEcRamByte(3, static_cast<std::uint8_t>(kHiOffsets[i] + 1u), lo);
        if (rc != 0) {
            snap.error = rc;
            return snap;
        }
        const std::uint16_t raw16 = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi) << 8) | lo);
        rawWords[i] = raw16;
        if (raw16 != 0xFFFFu) allFloating = false;
    }
    if (policy == R8PanelPolicy::SafeHardwareWrite && allFloating) {
        snap.error = -ENODEV;
        return snap;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        snap.corners[i] = r8OldForceDecodeRaw16(i, rawWords[i], policy);
    }

    std::uint8_t rawMode = 0;
    const int rc = ec.readEcRamByte(1, 0xa0, rawMode);
    if (rc != 0) {
        snap.error = rc;
        return snap;
    }
    snap.rawLedMode = rawMode;
    const std::uint8_t clamped = (policy == R8PanelPolicy::FaithfulElfReplay)
        ? (rawMode > 2u ? 2u : rawMode)
        : (rawMode > 3u ? 3u : rawMode);
    snap.ledMode = static_cast<R8OldForceLedMode>(clamped);
    return snap;
}

int r8OldForceWriteLedMode(R8EcTransport &ec, R8OldForceLedMode mode) {
    const int raw = static_cast<int>(mode);
    if (raw < 0 || raw > 3) return -EINVAL;
    return ec.writeEcRamByte(1, 0xa0, static_cast<std::uint8_t>(raw));
}

// ============================================================================
// 4. Offline Capture Registry Export
// ============================================================================

PanelActionTable r8NewPanelsActions() {
    static const PanelAction kActions[] = {
        {"gpt",    "gpt-mb-refresh",      false, decodeR8GptMb},
        {"gpt",    "gpt-mb-apply",        true,  decodeR8GptMb},
        {"nvl",    "nvl-mb3-refresh",     false, decodeR8NvlMb3},
        {"nvl",    "nvl-mb3-mode3-apply", true,  decodeR8NvlMb3},
        {"nvl",    "nvl-mb3-mode0-apply", true,  decodeR8NvlMb3},
        {"nvl",    "nvl-mb3-profile",     true,  decodeR8NvlMb3},
        {"global", "nvl-pressure-chart",  false, decodeR8PressureChart},
        {"global", "old-pressure-chart",  false, decodeR8PressureChart}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} } // namespace octool::core
