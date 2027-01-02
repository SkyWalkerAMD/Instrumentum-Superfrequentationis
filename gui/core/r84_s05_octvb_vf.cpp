// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s05_octvb_vf.h"
#include "board_panel.h"
#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <utility>

namespace octool { namespace core {

namespace {

constexpr std::uint32_t kMsrOcMailbox = 0x150u;
constexpr std::uint32_t kMsrFlexRatio = 0x194u;
constexpr std::uint32_t kMsrOcOptIn = 0x195u;
constexpr std::uint32_t kMsrCorePllVolt = 0x196u;
constexpr std::uint32_t kMsrPerfStatus = 0x198u;
constexpr std::uint32_t kMsrPerfCtl = 0x199u;
constexpr std::uint32_t kMsrTurboRatioLimit = 0x1ADu;
constexpr std::uint32_t kMsrPcodeInterface = 0x607u;
constexpr std::uint32_t kMsrPcodeData = 0x608u;
constexpr std::uint32_t kMsrUncoreRatioLimit = 0x620u;
constexpr std::uint32_t kMsrUncorePerfStatus = 0x621u;
constexpr std::uint32_t kMsrAtomTurboRatioLimit = 0x650u;
constexpr std::uint64_t kMmioSocBclkOffset = 0x5f60u;

constexpr std::uint32_t kOcmbRunBusy = 0x80000000u;
constexpr double kPcodeAcDcScale = 1000.0 * 9.5367431640625e-7; // 1000 * 2^-20

std::string hex32(std::uint32_t v) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << "0x" << std::hex << std::setfill('0') << std::setw(8) << v;
    return os.str();
}

std::string fixedDouble(double v, int prec) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << std::fixed << std::setprecision(prec) << v;
    return os.str();
}

int clampInt(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

int clampDoubleToInt(double v, int lo, int hi) {
    if (!std::isfinite(v)) return lo;
    const double dLo = static_cast<double>(lo);
    const double dHi = static_cast<double>(hi);
    if (v <= dLo) return lo;
    if (v >= dHi) return hi;
    return static_cast<int>(v);
}

int roundDoubleToIntClamped(double v, int lo, int hi) {
    if (!std::isfinite(v)) return lo;
    const double dLo = static_cast<double>(lo);
    const double dHi = static_cast<double>(hi);
    if (v <= dLo) return lo;
    if (v >= dHi) return hi;
    const long long r = std::llround(v);
    if (r < static_cast<long long>(lo)) return lo;
    if (r > static_cast<long long>(hi)) return hi;
    return static_cast<int>(r);
}

std::uint64_t packOctetRatios(const std::vector<int> &ratios) {
    std::uint64_t out = 0;
    const std::size_t n = std::min<std::size_t>(ratios.size(), 8u);
    for (std::size_t i = 0; i < n; ++i) {
        out |= (static_cast<std::uint64_t>(ratios[i] & 0xff) << (i * 8u));
    }
    return out;
}

std::vector<int> unpackOctetRatios(std::uint64_t raw) {
    std::vector<int> out(8u, 0);
    for (std::size_t i = 0; i < 8u; ++i) {
        out[i] = static_cast<int>((raw >> (i * 8u)) & 0xffu);
    }
    return out;
}

int decodeMsr198VoltMv(std::uint64_t raw198) {
    const std::uint32_t hi = static_cast<std::uint32_t>((raw198 >> 32) & 0xffffu);
    return static_cast<int>((static_cast<std::uint32_t>(hi) * 1000u) >> 13);
}

int decodeMsr198Ratio(std::uint64_t raw198) {
    return static_cast<int>((raw198 >> 8) & 0xffu);
}

int decodeMsr621RingRatio(std::uint64_t raw621) {
    return static_cast<int>(raw621 & 0xffu);
}

int decodeMsr621RingVoltMv(std::uint64_t raw621) {
    const std::uint32_t vid = static_cast<std::uint32_t>((raw621 >> 16) & 0xffffu);
    return static_cast<int>((vid * 1000u) >> 13);
}

int readModifyWriteOcmb(R8LowLevelBus &bus, std::uint32_t getCmdHi, std::uint32_t setCmdHi,
                        std::uint32_t clearMask, std::uint32_t setMask,
                        bool pollWrite, std::uint32_t postWriteDelayUs,
                        S05ExecutionMode mode, const OcmbLimits &limits) {
    const OcmbReply rd = s05OcmbTransfer(bus, 0u, getCmdHi, 0u, true, limits);
    if (rd.error != 0) return rd.error;
    if (mode == S05ExecutionMode::SafeHardwareWrite && rd.status != 0u) return -EIO;

    const std::uint32_t nextLo = (rd.dataLo & ~clearMask) | setMask;
    const bool doPoll = (mode == S05ExecutionMode::SafeHardwareWrite) ? true : pollWrite;
    const OcmbReply wr = s05OcmbTransfer(bus, 0u, setCmdHi, nextLo, doPoll, limits);
    if (wr.error != 0) return wr.error;
    if (mode == S05ExecutionMode::SafeHardwareWrite && wr.status != 0u) return -EIO;

    if (!doPoll && postWriteDelayUs > 0u) {
        const int drc = bus.clock().delayUs(postWriteDelayUs);
        if (drc != 0) return drc;
    }
    return 0;
}

bool isCancelled(const std::atomic<bool> *cancelled) {
    return cancelled != nullptr && cancelled->load();
}

// ---------------------------------------------------------------------------
// JSON & Edit Parsing Helpers for r84S05Actions()
// ---------------------------------------------------------------------------
using capture_json::Json;
using capture_json::check;

const Json *optMember(const Json &obj, const char *key) {
    if (obj.kind != Json::Object) return nullptr;
    const auto it = obj.members.find(key);
    return it == obj.members.end() ? nullptr : &it->second;
}

bool parseBoolJson(const Json &v) {
    check(v.kind == Json::Boolean, "Expected boolean JSON field");
    return v.text == "true";
}

int parseIntStringStrict(const std::string &s, int minVal, int maxVal) {
    check(!s.empty() && s.find('\0') == std::string::npos, "Expected non-empty integer text");
    check(s[0] != ' ' && s[0] != '\t' && s[0] != '\r' && s[0] != '\n',
          "Invalid leading whitespace in integer edit text");
    char *end = nullptr;
    errno = 0;
    const long long val = std::strtoll(s.c_str(), &end, 10);
    check(errno == 0 && end == s.c_str() + s.size(), "Invalid integer edit text");
    check(val >= static_cast<long long>(minVal) && val <= static_cast<long long>(maxVal),
          "Integer value out of range");
    return static_cast<int>(val);
}

double parseDoubleStringStrict(const std::string &s) {
    check(!s.empty() && s.find('\0') == std::string::npos, "Expected non-empty numeric text");
    check(s[0] != ' ' && s[0] != '\t' && s[0] != '\r' && s[0] != '\n',
          "Invalid leading whitespace in numeric text");
    const std::size_t numStart = (s[0] == '+' || s[0] == '-') ? 1u : 0u;
    if (numStart + 1u < s.size() && s[numStart] == '0' &&
        (s[numStart + 1u] == 'x' || s[numStart + 1u] == 'X')) {
        check(false, "Hexadecimal floating-point literal not allowed");
    }
    char *end = nullptr;
    errno = 0;
    const double val = std::strtod(s.c_str(), &end);
    check(errno == 0 && end == s.c_str() + s.size() && std::isfinite(val),
          "Invalid floating-point text");
    return val;
}

int parseIntJson(const Json &v, int minVal, int maxVal) {
    check(v.kind == Json::Number && !v.text.empty(), "Expected integer JSON number");
    for (std::size_t i = 0; i < v.text.size(); ++i) {
        const char c = v.text[i];
        check(c != '.' && c != 'e' && c != 'E', "Expected exact integer without fraction/exponent");
    }
    return parseIntStringStrict(v.text, minVal, maxVal);
}

double parseDoubleJson(const Json &v) {
    check(v.kind == Json::Number && !v.text.empty(), "Expected numeric JSON field");
    return parseDoubleStringStrict(v.text);
}

std::uint32_t parseWord32Json(const Json &v) {
    if (v.kind == Json::String) {
        return static_cast<std::uint32_t>(capture_json::word(v));
    }
    return static_cast<std::uint32_t>(capture_json::uint(v, 0xffffffffu));
}

S05ExecutionMode parseModeStr(const std::string &s) {
    if (s == "safe" || s == "SafeHardwareWrite") return S05ExecutionMode::SafeHardwareWrite;
    if (s == "faithful" || s == "FaithfulElfReplay") return S05ExecutionMode::FaithfulElfReplay;
    check(false, "Unknown S05 execution mode (expected 'safe' or 'faithful')");
    return S05ExecutionMode::SafeHardwareWrite;
}

S05ExecutionMode resolveMode(const Json &inputs,
                             const std::map<std::string, std::string> *edits) {
    if (edits) {
        const auto it = edits->find("mode");
        if (it != edits->end()) return parseModeStr(it->second);
    }
    if (const Json *m = optMember(inputs, "mode")) {
        check(m->kind == Json::String, "Expected string 'mode'");
        return parseModeStr(m->text);
    }
    return S05ExecutionMode::SafeHardwareWrite;
}

S05IntelGen parseGenStr(const std::string &s) {
    if (s == "cml" || s == "legacy") return S05IntelGen::LegacyCml;
    if (s == "z790" || s == "adl" || s == "rpl" || s == "rkl") return S05IntelGen::AdlRplRkl;
    if (s == "arl") return S05IntelGen::ArrowLake;
    if (s == "nvl") return S05IntelGen::NovaLake;
    if (s == "spr" || s == "spr-ws" || s == "hedt") return S05IntelGen::SprHedt;
    check(false, "Unknown S05 Intel generation");
    return S05IntelGen::AdlRplRkl;
}

std::vector<int> parseIntArray(const Json &arr, int minVal, int maxVal, std::size_t maxLen) {
    check(arr.kind == Json::Array && arr.items.size() <= maxLen, "Expected bounded integer array");
    std::vector<int> out;
    out.reserve(arr.items.size());
    for (std::size_t i = 0; i < arr.items.size(); ++i) {
        out.push_back(parseIntJson(arr.items[i], minVal, maxVal));
    }
    return out;
}

std::vector<double> parseDoubleArray(const Json &arr, std::size_t maxLen) {
    check(arr.kind == Json::Array && arr.items.size() <= maxLen, "Expected bounded numeric array");
    std::vector<double> out;
    out.reserve(arr.items.size());
    for (std::size_t i = 0; i < arr.items.size(); ++i) {
        out.push_back(parseDoubleJson(arr.items[i]));
    }
    return out;
}

void verifyAllowedEdits(const std::map<std::string, std::string> *edits,
                        const std::vector<const char *> &allowed) {
    if (!edits) return;
    for (const auto &kv : *edits) {
        bool ok = false;
        for (const char *name : allowed) {
            if (kv.first == name) {
                ok = true;
                break;
            }
        }
        check(ok, "Unknown S05 edit control");
    }
}

bool parseBoostKind(const std::string &s, OctvbBoostRequest::Kind &out) {
    if (s == "+1" || s == "plus1") {
        out = OctvbBoostRequest::Kind::Plus1;
        return true;
    }
    if (s == "+2" || s == "plus2") {
        out = OctvbBoostRequest::Kind::Plus2;
        return true;
    }
    if (s == "until_mhz" || s == "until") {
        out = OctvbBoostRequest::Kind::UntilMhz;
        return true;
    }
    return false;
}

void emitBoostPlanFields(BoardPanelResult &result, const OctvbBoostPlan &plan) {
    result.fields.emplace_back("boost.error", "Boost plan status",
                               std::to_string(plan.error),
                               plan.error == 0 ? "ok" : "error");
    result.fields.emplace_back("boost.dialog_title", "Dialog title",
                               plan.dialogTitle, plan.dialogTitle);
    result.fields.emplace_back("boost.dialog_message", "Dialog message",
                               plan.dialogMessage, plan.dialogMessage);
    result.fields.emplace_back("boost.bclk_mhz", "Normalized BCLK (MHz)",
                               fixedDouble(plan.normalizedBclkMhz, 3),
                               fixedDouble(plan.normalizedBclkMhz, 2) + " MHz");
    for (std::size_t i = 0; i < plan.newTrlRatios.size(); ++i) {
        const std::string key = "boost.trl." + std::to_string(i);
        const std::string val = std::to_string(plan.newTrlRatios[i]);
        result.fields.emplace_back(key, "New TRL Ratio " + std::to_string(i), val, val + "x");
    }
    for (std::size_t i = 0; i < plan.newPerCoreRatios.size(); ++i) {
        const std::string key = "boost.percore." + std::to_string(i);
        const std::string val = std::to_string(plan.newPerCoreRatios[i]);
        result.fields.emplace_back(key, "New Per-Core Ratio " + std::to_string(i), val, val + "x");
    }
    for (std::size_t i = 0; i < plan.entries.size(); ++i) {
        const OctvbEntry &e = plan.entries[i];
        const std::string pfx = "boost.row." + std::to_string(i);
        const std::string raw = std::to_string(e.tempA) + "," + std::to_string(e.binsA) + "," +
                                std::to_string(e.tempB) + "," + std::to_string(e.binsB);
        result.fields.emplace_back(pfx, "OCTVB Row " + std::to_string(i), raw,
                                   "TA=" + std::to_string(e.tempA) + " BA=" + std::to_string(e.binsA) +
                                   " TB=" + std::to_string(e.tempB) + " BB=" + std::to_string(e.binsB));
    }
}

// ---------------------------------------------------------------------------
// 11 Offline Capture Decoders Registered by r84S05Actions()
// ---------------------------------------------------------------------------

// Action 1: z790 / s05-octvb-cml-apply (editable)
void decodeS05OctvbCmlApply(const Json &inputs, BoardPanelResult &result,
                            const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 OCTVB CML");
    verifyAllowedEdits(edits, {"mode", "row0_tempA", "row0_binsA", "row0_tempB"});
    const S05ExecutionMode mode = resolveMode(inputs, edits);
    const Json &rows = inputs.at("rows");
    check(rows.kind == Json::Array && !rows.items.empty() && rows.items.size() <= 10u,
          "Expected 1..10 CML OCTVB rows");

    std::vector<OctvbEntry> entries;
    entries.reserve(rows.items.size());
    for (std::size_t i = 0; i < rows.items.size(); ++i) {
        const Json &r = rows.items[i];
        check(r.kind == Json::Object, "Expected OCTVB row object");
        OctvbEntry e;
        e.index = static_cast<int>(i + 1u);
        e.tempA = parseIntJson(r.at("tempA"), 0, 255);
        e.binsA = parseIntJson(r.at("binsA"), 0, 255);
        e.tempB = parseIntJson(r.at("tempB"), 0, 255);
        e.binsB = 0; // CML drops binsB
        entries.push_back(e);
    }
    if (edits) {
        auto it = edits->find("row0_tempA");
        if (it != edits->end()) entries[0].tempA = parseIntStringStrict(it->second, 0, 255);
        it = edits->find("row0_binsA");
        if (it != edits->end()) entries[0].binsA = parseIntStringStrict(it->second, 0, 255);
        it = edits->find("row0_tempB");
        if (it != edits->end()) entries[0].tempB = parseIntStringStrict(it->second, 0, 255);
    }

    result.panel = "octvb";
    result.fields.emplace_back("mode", "Execution mode",
                               mode == S05ExecutionMode::SafeHardwareWrite ? "safe" : "faithful",
                               mode == S05ExecutionMode::SafeHardwareWrite ? "SafeHardwareWrite" : "FaithfulElfReplay");
    std::size_t written = entries.size();
    bool rangeThrow = false;
    std::size_t droppedRows = 0;
    if (mode == S05ExecutionMode::FaithfulElfReplay) {
        if (entries.size() < 8u) {
            rangeThrow = true;
            written = 0;
        } else if (entries.size() > 8u) {
            droppedRows = entries.size() - 8u;
            written = 8u;
        }
    }
    result.fields.emplace_back("written_rows", "Rows written", std::to_string(written), std::to_string(written));
    result.fields.emplace_back("dropped_rows", "Rows dropped (8-row cap)", std::to_string(droppedRows),
                               std::to_string(droppedRows));
    result.fields.emplace_back("hardcoded_8row_throw", "ELF <8 rows std::out_of_range",
                               rangeThrow ? "true" : "false", rangeThrow ? "ERANGE" : "none");
    for (std::size_t i = 0; i < written; ++i) {
        const int clampedA = clampInt(entries[i].tempA, 0, 0x73);
        const std::uint32_t cmdHi = 0x80000025u | ((static_cast<std::uint32_t>(entries[i].index) & 0xffu) << 8);
        const std::uint32_t dataLo = ((static_cast<std::uint32_t>(entries[i].tempB) & 0xffu) << 16) |
                                     ((static_cast<std::uint32_t>(clampedA) & 0xffu) << 8) |
                                     (static_cast<std::uint32_t>(entries[i].binsA) & 0xffu);
        result.fields.emplace_back("row." + std::to_string(i) + ".cmd", "OCMB Write",
                                   hex32(cmdHi) + ":" + hex32(dataLo),
                                   "TA=" + std::to_string(clampedA) + " BA=" + std::to_string(entries[i].binsA) +
                                   " TB=" + std::to_string(entries[i].tempB));
    }
    result.panelTextEdits.emplace_back("row0_tempA", "Row 0 Temp A", std::to_string(entries[0].tempA));
    result.detail = rangeThrow ? "Faithful CML 8-row loop threw std::out_of_range" : "Applied";
}

// Action 2: z790 / s05-octvb3-apply (editable)
void decodeS05Octvb3Apply(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 octvb3");
    verifyAllowedEdits(edits, {"mode", "boost_action", "target_mhz", "selector_idx"});
    const S05ExecutionMode mode = resolveMode(inputs, edits);
    int selectorIdx = inputs.has("selector_idx") ? parseIntJson(inputs.at("selector_idx"), 0, 32) : 0;
    const bool isRpl = inputs.has("is_rpl") && parseBoolJson(inputs.at("is_rpl"));
    const double bclk = inputs.has("bclk_mhz") ? parseDoubleJson(inputs.at("bclk_mhz")) : 100.0;
    double targetMhz = inputs.has("target_mhz") ? parseDoubleJson(inputs.at("target_mhz")) : 0.0;
    std::string boostAction;
    if (inputs.has("boost_action")) {
        check(inputs.at("boost_action").kind == Json::String, "Expected string boost_action");
        boostAction = inputs.at("boost_action").text;
    }

    if (edits) {
        auto it = edits->find("selector_idx");
        if (it != edits->end()) selectorIdx = parseIntStringStrict(it->second, 0, 32);
        it = edits->find("target_mhz");
        if (it != edits->end()) targetMhz = parseDoubleStringStrict(it->second);
        it = edits->find("boost_action");
        if (it != edits->end()) boostAction = it->second;
    }
    check(std::isfinite(bclk) && (bclk == 0.0 || (bclk >= 20.0 && bclk <= 700.0)), "octvb3 bclk_mhz out of range");
    check(std::isfinite(targetMhz) && targetMhz >= 0.0 && targetMhz <= 20000.0, "octvb3 target_mhz out of range");

    result.panel = "octvb3";
    result.fields.emplace_back("selector_idx", "Selector index", std::to_string(selectorIdx),
                               selectorIdx == 0 ? "By Core Usage" : ("Core" + std::to_string(selectorIdx - 1)));
    result.fields.emplace_back("is_rpl", "Raptor Lake +30C offset", isRpl ? "true" : "false", isRpl ? "+30C" : "+0C");

    if (!boostAction.empty()) {
        OctvbBoostRequest req;
        check(parseBoostKind(boostAction, req.kind), "Unknown octvb3 boost_action");
        req.bclkMhz = bclk;
        req.targetMhz = targetMhz;
        req.isRpl = isRpl;
        req.mode = mode;
        const std::vector<int> trl = inputs.has("trl_ratios")
                                         ? parseIntArray(inputs.at("trl_ratios"), 0, 120, 10u)
                                         : std::vector<int>{55, 55, 53, 53, 52, 52, 51, 51};
        const std::vector<int> pc = inputs.has("percore_ratios")
                                        ? parseIntArray(inputs.at("percore_ratios"), 0, 120, 32u)
                                        : trl;
        const OctvbBoostPlan plan = s05ComputeOctvbBoost(S05IntelGen::AdlRplRkl, trl, pc, {}, req);
        emitBoostPlanFields(result, plan);
        result.detail = plan.dialogMessage.empty() ? "octvb3 boost computed" : plan.dialogMessage;
    } else {
        const Json &rows = inputs.at("rows");
        check(rows.kind == Json::Array && !rows.items.empty() && rows.items.size() <= 10u,
              "Expected 1..10 octvb3 rows");
        const std::size_t writePasses = (selectorIdx == 0 && mode == S05ExecutionMode::FaithfulElfReplay) ? 2u : 1u;
        result.fields.emplace_back("write_passes_per_row", "Writes per row",
                                   std::to_string(writePasses), std::to_string(writePasses));
        for (std::size_t i = 0; i < rows.items.size(); ++i) {
            const Json &r = rows.items[i];
            check(r.kind == Json::Object, "Expected octvb3 row object");
            const int tA = clampInt(parseIntJson(r.at("tempA"), 0, 255), 0, 0x73);
            const int bA = parseIntJson(r.at("binsA"), 0, 255);
            const int tB = parseIntJson(r.at("tempB"), 0, 255);
            const int bB = parseIntJson(r.at("binsB"), 0, 255);
            const std::uint32_t dataLo = ((static_cast<std::uint32_t>(bB) & 0xffu) << 24) |
                                         ((static_cast<std::uint32_t>(tB) & 0xffu) << 16) |
                                         ((static_cast<std::uint32_t>(tA) & 0xffu) << 8) |
                                         (static_cast<std::uint32_t>(bA) & 0xffu);
            result.fields.emplace_back("row." + std::to_string(i) + ".data", "Packed 4-byte OCMB",
                                       hex32(dataLo), hex32(dataLo));
        }
        result.detail = "Applied";
    }
    result.panelTextEdits.emplace_back("target_mhz", "Target MHz", fixedDouble(targetMhz, 1));
}

// Action 3: arl / s05-octvb4-apply (editable)
void decodeS05Octvb4Apply(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 octvb4");
    verifyAllowedEdits(edits, {"mode", "boost_action", "target_mhz", "selector_idx"});
    const S05ExecutionMode mode = resolveMode(inputs, edits);
    int selectorIdx = inputs.has("selector_idx") ? parseIntJson(inputs.at("selector_idx"), 0, 64) : 0;
    const double bclk = inputs.has("bclk_mhz") ? parseDoubleJson(inputs.at("bclk_mhz")) : 100.0;
    double targetMhz = inputs.has("target_mhz") ? parseDoubleJson(inputs.at("target_mhz")) : 0.0;
    std::string boostAction = "+1";
    if (inputs.has("boost_action")) {
        check(inputs.at("boost_action").kind == Json::String, "Expected string boost_action");
        boostAction = inputs.at("boost_action").text;
    }

    if (edits) {
        auto it = edits->find("selector_idx");
        if (it != edits->end()) selectorIdx = parseIntStringStrict(it->second, 0, 64);
        it = edits->find("target_mhz");
        if (it != edits->end()) targetMhz = parseDoubleStringStrict(it->second);
        it = edits->find("boost_action");
        if (it != edits->end()) boostAction = it->second;
    }
    check(std::isfinite(bclk) && (bclk == 0.0 || (bclk >= 20.0 && bclk <= 700.0)), "octvb4 bclk_mhz out of range");
    check(std::isfinite(targetMhz) && targetMhz >= 0.0 && targetMhz <= 20000.0, "octvb4 target_mhz out of range");

    const std::vector<int> trl = parseIntArray(inputs.at("trl_ratios"), 0, 120, 10u);
    const std::vector<int> pc = inputs.has("percore_ratios")
                                    ? parseIntArray(inputs.at("percore_ratios"), 0, 120, 32u)
                                    : trl;
    OctvbBoostRequest req;
    check(parseBoostKind(boostAction, req.kind), "Unknown octvb4 boost_action");
    req.bclkMhz = bclk;
    req.targetMhz = targetMhz;
    req.mode = mode;

    const OctvbBoostPlan plan = s05ComputeOctvbBoost(S05IntelGen::ArrowLake, trl, pc, {}, req);
    result.panel = "octvb4";
    result.fields.emplace_back("selector_idx", "Selector index", std::to_string(selectorIdx), std::to_string(selectorIdx));
    result.fields.emplace_back("run_busy_polled", "OCMB RUN_BUSY polling",
                               mode == S05ExecutionMode::SafeHardwareWrite ? "true" : "false",
                               mode == S05ExecutionMode::SafeHardwareWrite ? "polled" : "unpolled_back_to_back");
    emitBoostPlanFields(result, plan);
    result.panelTextEdits.emplace_back("boost_action", "Boost Action", boostAction);
    result.detail = plan.dialogMessage.empty() ? "octvb4 apply" : plan.dialogMessage;
}

// Action 4: nvl / s05-octvb5-apply (editable)
void decodeS05Octvb5Apply(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 octvb5");
    verifyAllowedEdits(edits, {"mode", "compute_unit", "boost_action", "target_mhz", "selector_idx"});
    const S05ExecutionMode mode = resolveMode(inputs, edits);
    int cu = inputs.has("compute_unit") ? parseIntJson(inputs.at("compute_unit"), 0, 1) : 0;
    int selectorIdx = inputs.has("selector_idx") ? parseIntJson(inputs.at("selector_idx"), 0, 64) : 0;
    const double bclk = inputs.has("bclk_mhz") ? parseDoubleJson(inputs.at("bclk_mhz")) : 100.0;
    double targetMhz = inputs.has("target_mhz") ? parseDoubleJson(inputs.at("target_mhz")) : 0.0;
    std::string boostAction = "+2";
    if (inputs.has("boost_action")) {
        check(inputs.at("boost_action").kind == Json::String, "Expected string boost_action");
        boostAction = inputs.at("boost_action").text;
    }

    if (edits) {
        auto it = edits->find("compute_unit");
        if (it != edits->end()) cu = parseIntStringStrict(it->second, 0, 1);
        it = edits->find("selector_idx");
        if (it != edits->end()) selectorIdx = parseIntStringStrict(it->second, 0, 64);
        it = edits->find("target_mhz");
        if (it != edits->end()) targetMhz = parseDoubleStringStrict(it->second);
        it = edits->find("boost_action");
        if (it != edits->end()) boostAction = it->second;
    }
    check(std::isfinite(bclk) && (bclk == 0.0 || (bclk >= 20.0 && bclk <= 700.0)), "octvb5 bclk_mhz out of range");
    check(std::isfinite(targetMhz) && targetMhz >= 0.0 && targetMhz <= 20000.0, "octvb5 target_mhz out of range");

    const std::vector<int> trlCu = parseIntArray(inputs.at("trl_ratios_cu"), 0, 120, 8u);
    const std::vector<int> pc = inputs.has("percore_ratios")
                                    ? parseIntArray(inputs.at("percore_ratios"), 0, 120, 32u)
                                    : trlCu;
    const std::vector<double> gran = inputs.has("granular_minus")
                                         ? parseDoubleArray(inputs.at("granular_minus"), 32u)
                                         : std::vector<double>();
    for (std::size_t i = 0; i < gran.size(); ++i) {
        check(std::isfinite(gran[i]) && gran[i] >= -10000.0 && gran[i] <= 10000.0, "octvb5 granular_minus out of range");
    }

    OctvbBoostRequest req;
    check(parseBoostKind(boostAction, req.kind), "Unknown octvb5 boost_action");
    req.bclkMhz = bclk;
    req.targetMhz = targetMhz;
    req.computeUnit = cu;
    req.mode = mode;

    const OctvbBoostPlan plan = s05ComputeOctvbBoost(S05IntelGen::NovaLake, trlCu, pc, gran, req);
    const std::uint32_t trlCmdBaseA = (cu == 0) ? 0x84000024u : 0x84200024u;
    result.panel = "octvb5";
    result.fields.emplace_back("compute_unit", "Compute Unit", std::to_string(cu), cu == 0 ? "CU0" : "CU1");
    result.fields.emplace_back("selector_idx", "Selector index", std::to_string(selectorIdx), std::to_string(selectorIdx));
    result.fields.emplace_back("trl_cmd_base_a", "OCTVB_NVL TRL TempA Base", hex32(trlCmdBaseA), hex32(trlCmdBaseA));
    emitBoostPlanFields(result, plan);
    result.panelTextEdits.emplace_back("target_mhz", "Target MHz", fixedDouble(targetMhz, 1));
    result.detail = plan.dialogMessage.empty() ? "octvb5 silent return (no popup)" : plan.dialogMessage;
}

// Action 5: z790 / s05-vfpoints-core-apply (editable)
void decodeS05VfPointsCoreApply(const Json &inputs, BoardPanelResult &result,
                                const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 vfpoints core");
    verifyAllowedEdits(edits, {"mode", "selected_row", "offset_mv"});
    const S05ExecutionMode mode = resolveMode(inputs, edits);
    const Json &rawList = inputs.at("raw_lo32_list");
    check(rawList.kind == Json::Array && !rawList.items.empty() && rawList.items.size() <= 15u,
          "Expected 1..15 VF point raw_lo32 entries");

    int selectedRow = parseIntJson(inputs.at("selected_row"), 0, 14);
    int offsetMv = parseIntJson(inputs.at("offset_mv"), -1000, 1000);
    if (edits) {
        auto it = edits->find("selected_row");
        if (it != edits->end()) selectedRow = parseIntStringStrict(it->second, 0, 14);
        it = edits->find("offset_mv");
        if (it != edits->end()) offsetMv = parseIntStringStrict(it->second, -1000, 1000);
    }
    check(selectedRow >= 0 && static_cast<std::size_t>(selectedRow) < rawList.items.size(),
          "selected_row out of range");

    const VfCodecVariant variant = (mode == S05ExecutionMode::SafeHardwareWrite)
                                       ? VfCodecVariant::SafeExact
                                       : VfCodecVariant::ElfLegacyCoreTrunc;
    std::uint32_t encodedLo32 = 0;
    const int encRc = s05EncodeVfOffsetLo32(offsetMv, variant, encodedLo32);
    check(encRc == 0, "VF offset mV out of S11.0.10 range");

    result.panel = "vfpoints";
    for (std::size_t i = 0; i < rawList.items.size(); ++i) {
        const std::uint32_t raw = parseWord32Json(rawList.items[i]);
        const int ratio = static_cast<int>(raw & 0xffu);
        const int decMv = s05DecodeVfOffsetMv(raw, variant);
        result.fields.emplace_back("point." + std::to_string(i + 1u),
                                   "VF Point " + std::to_string(i + 1u),
                                   hex32(raw),
                                   "Ratio=" + std::to_string(ratio) + " Offset=" + std::to_string(decMv) + "mv");
    }
    const int writePt = selectedRow + 1;
    const std::uint32_t cmdHi = 0x80000011u | (static_cast<std::uint32_t>(writePt) << 16);
    result.fields.emplace_back("write.point_index", "Write VF point index", std::to_string(writePt), std::to_string(writePt));
    result.fields.emplace_back("write.cmd_hi", "Write OCMB cmdHi", hex32(cmdHi), hex32(cmdHi));
    result.fields.emplace_back("write.encoded_lo32", "Encoded S11.0.10 lo32", hex32(encodedLo32),
                               std::to_string(s05DecodeVfOffsetMv(encodedLo32, variant)) + "mv");
    result.panelTextEdits.emplace_back("offset_mv", "Offset (mV)", std::to_string(offsetMv));
    result.detail = "vfpoints core apply";
}

// Action 6: global / s05-vfpoints-ring-apply (editable)
void decodeS05VfPointsRingApply(const Json &inputs, BoardPanelResult &result,
                                const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 vfpoints_ring");
    verifyAllowedEdits(edits, {"mode", "selected_row", "offset_mv", "tile"});
    const S05ExecutionMode mode = resolveMode(inputs, edits);
    check(inputs.at("gen").kind == Json::String, "Expected string 'gen'");
    const S05IntelGen gen = parseGenStr(inputs.at("gen").text);
    const bool isNvl = (gen == S05IntelGen::NovaLake);
    int tile = inputs.has("tile") ? parseIntJson(inputs.at("tile"), 0, 1) : 0;
    const Json &rawList = inputs.at("raw_lo32_list");
    const std::size_t maxRows = isNvl ? 16u : 15u;
    check(rawList.kind == Json::Array && !rawList.items.empty() && rawList.items.size() <= maxRows,
          "Expected bounded ring VF point array");

    int selectedRow = parseIntJson(inputs.at("selected_row"), 0, static_cast<int>(maxRows - 1u));
    int offsetMv = parseIntJson(inputs.at("offset_mv"), -1000, 1000);
    if (edits) {
        auto it = edits->find("tile");
        if (it != edits->end()) tile = parseIntStringStrict(it->second, 0, 1);
        it = edits->find("selected_row");
        if (it != edits->end()) selectedRow = parseIntStringStrict(it->second, 0, static_cast<int>(maxRows - 1u));
        it = edits->find("offset_mv");
        if (it != edits->end()) offsetMv = parseIntStringStrict(it->second, -1000, 1000);
    }
    check(selectedRow >= 0 && static_cast<std::size_t>(selectedRow) < rawList.items.size(),
          "selected_row out of range");

    const VfCodecVariant variant = (mode == S05ExecutionMode::SafeHardwareWrite)
                                       ? VfCodecVariant::SafeExact
                                       : VfCodecVariant::ElfRoundingWithSub1;
    std::uint32_t encodedLo32 = 0;
    check(s05EncodeVfOffsetLo32(offsetMv, variant, encodedLo32) == 0, "VF offset mV out of S11.0.10 range");

    const int writePt = isNvl
                            ? (mode == S05ExecutionMode::SafeHardwareWrite ? selectedRow : ((selectedRow + 1) & 0xf))
                            : (selectedRow + 1);
    const std::uint32_t cid = inputs.has("nvl_cid") ? parseWord32Json(inputs.at("nvl_cid")) : 0u;
    const bool dropDomain2 = isNvl && inputs.has("legacy_ring_writer") && parseBoolJson(inputs.at("legacy_ring_writer")) &&
                             (mode == S05ExecutionMode::FaithfulElfReplay);
    const std::uint32_t domField = dropDomain2 ? 0u : 2u;
    const std::uint32_t cmdHi = isNvl
                                    ? (0x84000033u | ((static_cast<std::uint32_t>(writePt) & 0xfu) << 27) |
                                       ((cid & 0x1fffu) << 13) | (domField << 8))
                                    : (0x80000211u | ((static_cast<std::uint32_t>(writePt) & 0xffu) << 16));

    result.panel = "vfpoints_ring";
    result.fields.emplace_back("tile", "Ring Tile", std::to_string(tile), "Ring Tile " + std::to_string(tile));
    result.fields.emplace_back("write.point_index", "Write VF point index", std::to_string(writePt), std::to_string(writePt));
    result.fields.emplace_back("write.domain", "Encoded OC Domain", std::to_string(domField),
                               domField == 2u ? "Ring (2)" : "Core (0 - DROPPED)");
    result.fields.emplace_back("write.cmd_hi", "Write OCMB cmdHi", hex32(cmdHi), hex32(cmdHi));
    result.fields.emplace_back("write.encoded_lo32", "Encoded S11.0.10 lo32", hex32(encodedLo32),
                               std::to_string(s05DecodeVfOffsetMv(encodedLo32, variant)) + "mv");
    result.panelTextEdits.emplace_back("offset_mv", "Offset (mV)", std::to_string(offsetMv));
    result.detail = "vfpoints_ring apply";
}

// Action 7: arl / s05-vfpoints-arl-apply (editable)
void decodeS05VfPointsArlApply(const Json &inputs, BoardPanelResult &result,
                               const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 vf_points_arl");
    verifyAllowedEdits(edits, {"mode", "point_idx", "offset_mv", "drag_delta_mv"});
    const S05ExecutionMode mode = resolveMode(inputs, edits);
    const int domain = inputs.has("domain") ? parseIntJson(inputs.at("domain"), 0, 31) : 0;
    const bool perCore = inputs.has("per_core") && parseBoolJson(inputs.at("per_core"));
    const std::uint32_t coreMask = inputs.has("core_mask") ? parseWord32Json(inputs.at("core_mask")) : 1u;
    int pointIdx = parseIntJson(inputs.at("point_idx"), 0, 14);
    int offsetMv = parseIntJson(inputs.at("offset_mv"), -1000, 1000);
    int dragDeltaMv = inputs.has("drag_delta_mv") ? parseIntJson(inputs.at("drag_delta_mv"), -500, 500) : 0;

    if (edits) {
        auto it = edits->find("point_idx");
        if (it != edits->end()) pointIdx = parseIntStringStrict(it->second, 0, 14);
        it = edits->find("offset_mv");
        if (it != edits->end()) offsetMv = parseIntStringStrict(it->second, -1000, 1000);
        it = edits->find("drag_delta_mv");
        if (it != edits->end()) dragDeltaMv = parseIntStringStrict(it->second, -500, 500);
    }

    const int finalMv = offsetMv + dragDeltaMv;
    const VfCodecVariant variant = (mode == S05ExecutionMode::SafeHardwareWrite)
                                       ? VfCodecVariant::SafeExact
                                       : VfCodecVariant::ElfRoundingWithCallerP1;
    std::uint32_t encodedLo32 = 0;
    check(s05EncodeVfOffsetLo32(finalMv, variant, encodedLo32) == 0, "ARL VF offset mV out of range");

    const int pt1Based = pointIdx + 1;
    const std::uint32_t cmdHi = 0x80000011u | (static_cast<std::uint32_t>(pt1Based) << 16) |
                                (static_cast<std::uint32_t>(domain) << 8);
    result.panel = "vf_points_arl";
    result.fields.emplace_back("domain", "OC Domain", std::to_string(domain), std::to_string(domain));
    result.fields.emplace_back("per_core", "Per-Core Mode", perCore ? "true" : "false", hex32(coreMask));
    result.fields.emplace_back("write.point_index", "1-based VF Point", std::to_string(pt1Based), std::to_string(pt1Based));
    result.fields.emplace_back("write.cmd_hi", "Write OCMB cmdHi", hex32(cmdHi), hex32(cmdHi));
    result.fields.emplace_back("write.encoded_lo32", "Encoded S11.0.10 lo32", hex32(encodedLo32),
                               std::to_string(finalMv) + "mv");
    if (inputs.has("msr196_ratio") && inputs.has("msr196_mv")) {
        const double ratio = parseDoubleJson(inputs.at("msr196_ratio"));
        const int mv = parseIntJson(inputs.at("msr196_mv"), 0, 3000);
        result.fields.emplace_back("vf_update.msr196", "Live MSR 0x196 Telemetry",
                                   fixedDouble(ratio, 2) + "," + std::to_string(mv),
                                   fixedDouble(ratio, 2) + " / " + std::to_string(mv) + "mV");
    }
    result.panelTextEdits.emplace_back("offset_mv", "Offset (mV)", std::to_string(offsetMv));
    result.detail = "vf_points_arl apply";
}

// Action 8: nvl / s05-vfpoints-nvl-apply (editable)
void decodeS05VfPointsNvlApply(const Json &inputs, BoardPanelResult &result,
                               const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 vf_points_nvl");
    verifyAllowedEdits(edits, {"mode", "point_idx", "offset_mv", "tile", "core_idx"});
    const S05ExecutionMode mode = resolveMode(inputs, edits);
    const bool ocLock = inputs.has("oc_lock") && parseBoolJson(inputs.at("oc_lock"));
    const bool ocEnable = !inputs.has("oc_enable") || parseBoolJson(inputs.at("oc_enable"));
    const bool ocOptIn = !inputs.has("oc_optin") || parseBoolJson(inputs.at("oc_optin"));

    OcGateStatus gate;
    gate.ocLock = ocLock;
    gate.ocEnable = ocEnable;
    gate.ocOptIn = (mode == S05ExecutionMode::FaithfulElfReplay) ? true : ocOptIn;
    gate.ok = !gate.ocLock && gate.ocEnable && gate.ocOptIn;
    if (gate.ocLock) gate.warningText += "OC Lock! ";
    if (!gate.ocEnable) gate.warningText += "OC Dis! ";
    if (!gate.ocOptIn) gate.warningText += "OC OptIn Dis! ";

    if (!gate.ok) {
        result.error = -EACCES;
        result.detail = gate.warningText;
        return;
    }

    const int domain = inputs.has("domain") ? parseIntJson(inputs.at("domain"), 0, 31) : 0;
    int tile = inputs.has("tile") ? parseIntJson(inputs.at("tile"), 0, 1) : 0;
    const bool perCore = inputs.has("per_core") && parseBoolJson(inputs.at("per_core"));
    int coreIdx = inputs.has("core_idx") ? parseIntJson(inputs.at("core_idx"), 0, 127) : 0;
    int pointIdx = parseIntJson(inputs.at("point_idx"), 0, 15);
    int offsetMv = parseIntJson(inputs.at("offset_mv"), -1000, 1000);
    if (edits) {
        auto it = edits->find("tile");
        if (it != edits->end()) tile = parseIntStringStrict(it->second, 0, 1);
        it = edits->find("core_idx");
        if (it != edits->end()) coreIdx = parseIntStringStrict(it->second, 0, 127);
        it = edits->find("point_idx");
        if (it != edits->end()) pointIdx = parseIntStringStrict(it->second, 0, 15);
        it = edits->find("offset_mv");
        if (it != edits->end()) offsetMv = parseIntStringStrict(it->second, -1000, 1000);
    }

    const VfCodecVariant variant = (mode == S05ExecutionMode::SafeHardwareWrite)
                                       ? VfCodecVariant::SafeExact
                                       : VfCodecVariant::ElfRoundingWithCallerP1;
    std::uint32_t encodedLo32 = 0;
    check(s05EncodeVfOffsetLo32(offsetMv, variant, encodedLo32) == 0, "NVL VF offset mV out of range");

    const std::uint32_t cid = static_cast<std::uint32_t>(perCore ? coreIdx : tile) & 0x1fffu;
    const std::uint32_t domField = perCore ? 0u : (static_cast<std::uint32_t>(domain) & 0x1fu);
    const std::uint32_t cmdHi = 0x84000033u | ((static_cast<std::uint32_t>(pointIdx) & 0xfu) << 27) |
                                (cid << 13) | (domField << 8);
    const unsigned dispatches = (mode == S05ExecutionMode::SafeHardwareWrite) ? 1u : 2u;

    result.panel = "vf_points_nvl";
    result.fields.emplace_back("r8.nvl_adc_ptr", "R8 NVL_ADC_READER", "nullptr", "MSR 0x196 only");
    result.fields.emplace_back("slot_dispatch_count", "Slot invocations per click",
                               std::to_string(dispatches),
                               dispatches == 1u ? "single-connect" : "double-connect quirk");
    result.fields.emplace_back("write.point_index", "0-based VF Point", std::to_string(pointIdx), std::to_string(pointIdx));
    result.fields.emplace_back("write.cmd_hi", "Write OCMB cmdHi", hex32(cmdHi), hex32(cmdHi));
    result.fields.emplace_back("write.encoded_lo32", "Encoded S11.0.10 lo32", hex32(encodedLo32),
                               std::to_string(offsetMv) + "mv");
    if (inputs.has("msr196_ratio") && inputs.has("msr196_mv")) {
        const double ratio = parseDoubleJson(inputs.at("msr196_ratio"));
        const int mv = parseIntJson(inputs.at("msr196_mv"), 0, 3000);
        result.fields.emplace_back("vf_update.msr196", "Live MSR 0x196 Telemetry",
                                   fixedDouble(ratio, 2) + "," + std::to_string(mv),
                                   fixedDouble(ratio, 2) + " / " + std::to_string(mv) + "mV");
    }
    result.panelTextEdits.emplace_back("offset_mv", "Offset (mV)", std::to_string(offsetMv));
    result.detail = "vf_points_nvl apply";
}

// Action 9: z790 / s05-target-diesense-propose (editable)
void decodeS05TargetDieSensePropose(const Json &inputs, BoardPanelResult &result,
                                    const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 target_diesense");
    verifyAllowedEdits(edits, {"llc_level", "selected_row", "target_diesense_mv"});
    const Json &pts = inputs.at("vf_points");
    check(pts.kind == Json::Array && !pts.items.empty() && pts.items.size() <= 16u,
          "Expected 1..16 vf_points entries");

    std::vector<VfPointEntry> currentPoints;
    currentPoints.reserve(pts.items.size());
    for (std::size_t i = 0; i < pts.items.size(); ++i) {
        const Json &p = pts.items[i];
        check(p.kind == Json::Object, "Expected vf_point object");
        VfPointEntry e;
        e.pointIndex = p.has("point_index") ? parseIntJson(p.at("point_index"), 0, 15) : static_cast<int>(i + 1u);
        e.ratio = parseIntJson(p.at("ratio"), 1, 120);
        e.offsetMv = parseIntJson(p.at("offset_mv"), -1000, 1000);
        currentPoints.push_back(e);
    }

    int llcLevel = parseIntJson(inputs.at("llc_level"), 1, 8);
    const double acLl = parseDoubleJson(inputs.at("ac_ll_mohm"));
    const double dcLl = parseDoubleJson(inputs.at("dc_ll_mohm"));
    check(std::isfinite(acLl) && acLl >= 0.0 && acLl <= 100.0 &&
          std::isfinite(dcLl) && dcLl >= 0.0 && dcLl <= 100.0,
          "ac_ll_mohm/dc_ll_mohm out of range");
    int selectedRow = parseIntJson(inputs.at("selected_row"), 0, static_cast<int>(currentPoints.size() - 1u));
    int targetMv = parseIntJson(inputs.at("target_diesense_mv"), 400, 2000);
    if (edits) {
        auto it = edits->find("llc_level");
        if (it != edits->end()) llcLevel = parseIntStringStrict(it->second, 1, 8);
        it = edits->find("selected_row");
        if (it != edits->end()) selectedRow = parseIntStringStrict(it->second, 0, static_cast<int>(currentPoints.size() - 1u));
        it = edits->find("target_diesense_mv");
        if (it != edits->end()) targetMv = parseIntStringStrict(it->second, 400, 2000);
    }

    double vrmLl = 0.0;
    check(s05LookupLlcLoadlineMohm(llcLevel, vrmLl), "Invalid LLC level");
    std::vector<DieSenseProposalRow> proposal;
    const int rc = s05ComputeDieSenseProposal(currentPoints, llcLevel, acLl, dcLl, selectedRow, targetMv, proposal);
    check(rc == 0, "Failed to compute target_diesense proposal");

    result.panel = "target_diesense";
    result.fields.emplace_back("llc.mohm", "VRM LLC Loadline (mOhm)", fixedDouble(vrmLl, 2),
                               fixedDouble(vrmLl, 2) + " mOhm");
    for (std::size_t i = 0; i < proposal.size(); ++i) {
        const DieSenseProposalRow &r = proposal[i];
        result.fields.emplace_back("proposed." + std::to_string(r.pointIndex),
                                   "Proposed VF Point " + std::to_string(r.pointIndex),
                                   std::to_string(r.proposedOffsetMv),
                                   "Ratio=" + std::to_string(r.ratio) + " Offset=" + std::to_string(r.proposedOffsetMv) + "mv");
    }
    result.fields.emplace_back("proposed_vfpt.text", "proposed_vfpt display",
                               s05FormatProposedVfTable(proposal), "generated");
    result.panelTextEdits.emplace_back("target_diesense_mv", "Target DieSense (mV)", std::to_string(targetMv));
    result.detail = "proposed_vfpt generated";
}

// Action 10: global / s05-vf-curve-sweep (READ-ONLY)
void decodeS05VfCurveSweep(const Json &inputs, BoardPanelResult &result,
                           const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 VF Curve sweep");
    check(!edits || edits->empty(), "s05-vf-curve-sweep is read-only");
    const S05ExecutionMode mode = resolveMode(inputs, nullptr);
    check(inputs.at("gen").kind == Json::String, "Expected string 'gen'");
    const S05IntelGen gen = parseGenStr(inputs.at("gen").text);
    const bool perCore = inputs.has("per_core") && parseBoolJson(inputs.at("per_core"));

    bool ocLock = false;
    bool ocEnable = true;
    bool ocOptIn = true;
    if (const Json *gateObj = optMember(inputs, "oc_gate")) {
        check(gateObj->kind == Json::Object, "Expected oc_gate object");
        ocLock = gateObj->has("oc_lock") && parseBoolJson(gateObj->at("oc_lock"));
        ocEnable = !gateObj->has("oc_enable") || parseBoolJson(gateObj->at("oc_enable"));
        ocOptIn = !gateObj->has("oc_optin") || parseBoolJson(gateObj->at("oc_optin"));
    }

    OcGateStatus gate;
    gate.ocLock = ocLock;
    gate.ocEnable = ocEnable;
    gate.ocOptIn = (mode == S05ExecutionMode::FaithfulElfReplay) ? true : ocOptIn;
    gate.ok = !gate.ocLock && gate.ocEnable && gate.ocOptIn;
    if (gate.ocLock) gate.warningText += "OC Lock! ";
    if (!gate.ocEnable) gate.warningText += "OC Dis! ";
    if (!gate.ocOptIn) gate.warningText += "OC OptIn Dis! ";

    if (gen == S05IntelGen::NovaLake && mode == S05ExecutionMode::SafeHardwareWrite && !gate.ok) {
        result.error = -EACCES;
        result.detail = gate.warningText;
        return;
    }

    const Json &sampleArr = inputs.at("sweep_samples");
    check(sampleArr.kind == Json::Array && sampleArr.items.size() <= 256u, "Expected bounded sweep_samples array");
    const int cancelAt = inputs.has("cancel_at_step") ? parseIntJson(inputs.at("cancel_at_step"), -1, 256) : -1;

    std::vector<VfCurveSample> samples;
    bool cancelled = false;
    for (std::size_t i = 0; i < sampleArr.items.size(); ++i) {
        if (cancelAt >= 0 && static_cast<int>(i) >= cancelAt) {
            cancelled = true;
            break;
        }
        const Json &s = sampleArr.items[i];
        check(s.kind == Json::Object, "Expected sweep sample object");
        VfCurveSample v;
        v.coreIndex = s.has("core") ? parseIntJson(s.at("core"), -1, 127) : (perCore ? 0 : -1);
        v.ratio = s.has("ratio") ? parseIntJson(s.at("ratio"), 1, 120) : 0;
        v.freqMhz = parseIntJson(s.at("freq_mhz"), 0, 12000);
        v.voltMv = parseIntJson(s.at("volt_mv"), 0, 3000);
        samples.push_back(v);
    }

    s05SortVfCurveSamples(samples, mode);
    const bool nvlNoRestoreQuirk = (gen == S05IntelGen::NovaLake && !perCore &&
                                    mode == S05ExecutionMode::FaithfulElfReplay);
    const bool turboRestored = !nvlNoRestoreQuirk;
    const bool arlDropCsvQuirk = ((gen == S05IntelGen::ArrowLake || gen == S05IntelGen::NovaLake) &&
                                  perCore && mode == S05ExecutionMode::FaithfulElfReplay);
    const std::string csvName = arlDropCsvQuirk ? "" : (perCore ? "PC_VF_Curve.csv" : "VF_Curve.csv");

    result.panel = "intel_vf_curve";
    result.fields.emplace_back("cancelled", "Sweep cancelled", cancelled ? "true" : "false",
                               cancelled ? "ECANCELED" : "complete");
    result.fields.emplace_back("turbo_limits_restored", "Turbo limits restored",
                               turboRestored ? "true" : "false",
                               turboRestored ? "Set_OcTurboRatioLimits" : "3x Get_OcTurboRatioLimits quirk");
    result.fields.emplace_back("csv_filename", "Exported CSV filename", csvName,
                               csvName.empty() ? "(discarded)" : csvName);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        result.fields.emplace_back("sample." + std::to_string(i), "VF Sample " + std::to_string(i),
                                   std::to_string(samples[i].freqMhz) + "," + std::to_string(samples[i].voltMv),
                                   s05AlignFreq(samples[i].freqMhz) + "MHz @ " + std::to_string(samples[i].voltMv) + "mV");
    }
    result.detail = cancelled ? "Cancelled with turbo restore check" : "VF curve sweep decoded";
}

// Action 11: global / s05-vf-trace-poll (READ-ONLY)
void decodeS05VfTracePoll(const Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *edits) {
    check(result.pciVendor == 0x8086u, "Expected an Intel (0x8086) capture for S05 VF trace");
    check(!edits || edits->empty(), "s05-vf-trace-poll is read-only");
    const S05ExecutionMode mode = resolveMode(inputs, nullptr);
    check(inputs.at("gen").kind == Json::String, "Expected string 'gen'");
    const S05IntelGen gen = parseGenStr(inputs.at("gen").text);
    const double bclk = inputs.has("bclk_mhz") ? parseDoubleJson(inputs.at("bclk_mhz")) : 100.0;
    check(std::isfinite(bclk) && bclk >= 20.0 && bclk <= 700.0, "vf-trace bclk_mhz out of range");
    const bool canStart = !inputs.has("can_start") || parseBoolJson(inputs.at("can_start"));
    const Json &sampleArr = inputs.at("samples");
    check(sampleArr.kind == Json::Array && sampleArr.items.size() <= 128u, "Expected bounded trace samples array");

    result.panel = "intel_vf_Trace_Thread";
    const std::uint64_t uiBlockUs = (!canStart && mode == S05ExecutionMode::FaithfulElfReplay) ? 1000000u : 0u;
    result.fields.emplace_back("can_start", "Trace ready", canStart ? "true" : "false", canStart ? "ready" : "idle");
    result.fields.emplace_back("ui_block_us", "UI thread sleep (us)", std::to_string(uiBlockUs),
                               uiBlockUs == 0u ? "non-blocking" : "1s UI stall quirk");

    if (canStart) {
        for (std::size_t i = 0; i < sampleArr.items.size(); ++i) {
            const Json &s = sampleArr.items[i];
            check(s.kind == Json::Object, "Expected trace sample object");
            int freqMhz = 0;
            int voltMv = 0;
            if ((gen == S05IntelGen::ArrowLake || gen == S05IntelGen::NovaLake) && s.has("msr196")) {
                double f = 0.0;
                const std::uint64_t raw196 = static_cast<std::uint64_t>(parseWord32Json(s.at("msr196")));
                s05DecodeMsr196PllVoltage(raw196, f, voltMv);
                freqMhz = roundDoubleToIntClamped(f, 0, 200000);
            } else if (s.has("msr198_lo") && s.has("msr198_hi")) {
                const std::uint64_t raw198 = (static_cast<std::uint64_t>(parseWord32Json(s.at("msr198_hi"))) << 32) |
                                             static_cast<std::uint64_t>(parseWord32Json(s.at("msr198_lo")));
                freqMhz = roundDoubleToIntClamped(static_cast<double>(decodeMsr198Ratio(raw198)) * bclk, 0, 200000);
                voltMv = decodeMsr198VoltMv(raw198);
            } else {
                check(false, "Trace sample requires msr196 or msr198_lo/msr198_hi");
            }
            if (s.has("adc_mv") && gen == S05IntelGen::NovaLake && s.has("use_adc") && parseBoolJson(s.at("use_adc"))) {
                voltMv = parseIntJson(s.at("adc_mv"), 0, 3000);
            }
            result.fields.emplace_back("trace." + std::to_string(i), "Trace sample " + std::to_string(i),
                                       std::to_string(freqMhz) + "," + std::to_string(voltMv),
                                       std::to_string(freqMhz) + "MHz / " + std::to_string(voltMv) + "mV");
        }
    }
    result.detail = canStart ? "VF trace polled" : "Waiting for trace start";
}

} // namespace

// ===========================================================================
// 0. Read-Only Intel Host / Generation Detection (CPUID leaf 1 first)
// ===========================================================================

int s05DetectIntelHost(R8LowLevelBus &bus, S05HostInfo &out) {
    out = S05HostInfo();
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;

    const CpuIdReply r1 = bus.cpuid(0u, 0x00000001u, 0u);
    if (r1.error != 0 || r1.words[0] == 0u) {
        // Unpopulated / legacy offline mock leaf 1: 0 PCI ops, preserve client default.
        out.detected = false;
        out.hasClientHostBridgeCapid0b = true;
        out.platformTag = "unknown";
        return 0;
    }

    const std::uint32_t eax = r1.words[0];
    const std::uint32_t baseFam = (eax >> 8) & 0x0Fu;
    const std::uint32_t extFam  = (eax >> 20) & 0xFFu;
    const std::uint32_t baseMod = (eax >> 4) & 0x0Fu;
    const std::uint32_t extMod  = (eax >> 16) & 0x0Fu;
    const std::uint32_t family  = (baseFam == 0x0Fu) ? (baseFam + extFam) : baseFam;
    const std::uint32_t model   = (baseFam == 0x06u || baseFam == 0x0Fu) ? ((extMod << 4) | baseMod) : baseMod;

    out.cpuidLeaf1Eax = eax;
    out.cpuFamily = static_cast<std::uint8_t>(family & 0xFFu);
    out.cpuModel = static_cast<std::uint8_t>(model & 0xFFu);
    out.cpuStepping = static_cast<std::uint8_t>(eax & 0x0Fu);

    if (family == 0x06u) {
        switch (model) {
        case 0x8Fu:
            out.detected = true;
            out.detectedGen = S05IntelGen::SprHedt;
            out.isServerHedt = true;
            out.hasClientHostBridgeCapid0b = false;
            out.platformTag = "spr-ws";
            return 0;
        case 0xCFu:
            out.detected = true;
            out.detectedGen = S05IntelGen::SprHedt;
            out.isServerHedt = true;
            out.hasClientHostBridgeCapid0b = false;
            out.platformTag = "emr";
            return 0;
        case 0xADu:
        case 0xAEu:
            out.detected = true;
            out.detectedGen = S05IntelGen::SprHedt;
            out.isServerHedt = true;
            out.hasClientHostBridgeCapid0b = false;
            out.platformTag = "gnr-sp";
            return 0;
        case 0xD7u:
            out.detected = true;
            out.detectedGen = S05IntelGen::NovaLake;
            out.isServerHedt = false;
            out.hasClientHostBridgeCapid0b = true;
            out.platformTag = "nvl";
            return 0;
        case 0xC5u:
        case 0xC6u:
        case 0xB5u:
            out.detected = true;
            out.detectedGen = S05IntelGen::ArrowLake;
            out.isServerHedt = false;
            out.hasClientHostBridgeCapid0b = true;
            out.platformTag = "arl";
            return 0;
        case 0x97u:
        case 0x9Au:
        case 0xBEu:
            out.detected = true;
            out.detectedGen = S05IntelGen::AdlRplRkl;
            out.isServerHedt = false;
            out.hasClientHostBridgeCapid0b = true;
            out.platformTag = "adl";
            return 0;
        case 0xB7u:
        case 0xBAu:
        case 0xBFu:
            out.detected = true;
            out.detectedGen = S05IntelGen::AdlRplRkl;
            out.isServerHedt = false;
            out.hasClientHostBridgeCapid0b = true;
            out.platformTag = "rpl";
            return 0;
        case 0xA7u:
            out.detected = true;
            out.detectedGen = S05IntelGen::AdlRplRkl;
            out.isServerHedt = false;
            out.hasClientHostBridgeCapid0b = true;
            out.platformTag = "rkl";
            return 0;
        case 0xA5u:
        case 0x9Eu:
            out.detected = true;
            out.detectedGen = S05IntelGen::LegacyCml;
            out.isServerHedt = false;
            out.hasClientHostBridgeCapid0b = true;
            out.platformTag = "cml";
            return 0;
        default:
            break;
        }
    }

    // Fallback ONLY on unrecognized CPUID model: single PCI 00:00.0+0x00 VID/DID check.
    std::uint32_t vidDid = 0u;
    if (bus.pciRead(0u, 0u, 0u, 0x00u, 4, vidDid) == 0 && (vidDid & 0xffffu) == 0x8086u) {
        const std::uint16_t did = static_cast<std::uint16_t>((vidDid >> 16) & 0xffffu);
        out.hostBridgeDid = did;
        if (did >= 0x09a0u && did <= 0x09b0u) {
            out.detected = true;
            out.detectedGen = S05IntelGen::SprHedt;
            out.isServerHedt = true;
            out.hasClientHostBridgeCapid0b = false;
            out.platformTag = "spr-hedt";
            return 0;
        }
        if (did >= 0xD700u && did <= 0xD740u) {
            out.detected = true;
            out.detectedGen = S05IntelGen::NovaLake;
            out.isServerHedt = false;
            out.hasClientHostBridgeCapid0b = true;
            out.platformTag = "nvl";
            return 0;
        }
        if (did >= 0x7D00u && did <= 0x7FFFu) {
            out.detected = true;
            out.detectedGen = S05IntelGen::ArrowLake;
            out.isServerHedt = false;
            out.hasClientHostBridgeCapid0b = true;
            out.platformTag = "arl";
            return 0;
        }
    }

    // Future / NVL silicon not matching known pre-NVL Family 6 models:
    if (family > 0x06u || (family == 0x06u && model > 0xCFu && model != 0xDDu)) {
        out.detected = true;
        out.detectedGen = S05IntelGen::NovaLake;
        out.isServerHedt = false;
        out.hasClientHostBridgeCapid0b = true;
        out.platformTag = "nvl";
    }
    return 0;
}

// ===========================================================================
// 1. Bounded OC Mailbox (MSR 0x150), PCode Mailbox (0x607/0x608) & Telemetry
// ===========================================================================

OcmbReply s05OcmbTransfer(R8LowLevelBus &bus, unsigned cpu,
                          std::uint32_t cmdHi, std::uint32_t dataLo,
                          bool pollCompletion, const OcmbLimits &limits) {
    OcmbReply reply;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) {
        reply.error = intelRc;
        return reply;
    }
    const int cp0 = bus.checkpoint();
    if (cp0 != 0) {
        reply.error = cp0;
        return reply;
    }

    const std::uint64_t reqWord = (static_cast<std::uint64_t>(cmdHi) << 32) |
                                  static_cast<std::uint64_t>(dataLo);
    const int wrc = bus.msrWrite(cpu, kMsrOcMailbox, reqWord);
    if (wrc != 0) {
        reply.error = wrc;
        return reply;
    }

    if (!pollCompletion) {
        return reply;
    }

    const unsigned maxPolls = limits.maxBusyPolls > 0u ? limits.maxBusyPolls : 1u;
    for (unsigned p = 1u; p <= maxPolls; ++p) {
        const int cp = bus.checkpoint();
        if (cp != 0) {
            reply.error = cp;
            return reply;
        }
        std::uint64_t raw = 0;
        const int rrc = bus.msrRead(cpu, kMsrOcMailbox, raw);
        if (rrc != 0) {
            reply.error = rrc;
            return reply;
        }
        reply.polls = p;
        reply.dataLo = static_cast<std::uint32_t>(raw & 0xffffffffu);
        reply.cmdHi = static_cast<std::uint32_t>((raw >> 32) & 0xffffffffu);
        reply.status = static_cast<std::uint8_t>(reply.cmdHi & 0xffu);
        if ((reply.cmdHi & kOcmbRunBusy) == 0u) {
            return reply;
        }
        if (p < maxPolls && limits.pollDelayUs > 0u) {
            const int drc = bus.clock().delayUs(limits.pollDelayUs);
            if (drc != 0) {
                reply.error = drc;
                return reply;
            }
        }
    }

    reply.error = -ETIMEDOUT;
    return reply;
}

int s05PcodeMailboxRead(R8LowLevelBus &bus, std::uint32_t cmd,
                        std::uint32_t &dataOut, std::uint32_t delayUs) {
    dataOut = 0u;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;
    const int cp0 = bus.checkpoint();
    if (cp0 != 0) return cp0;

    const int wrc = bus.msrWrite(0u, kMsrPcodeInterface, static_cast<std::uint64_t>(cmd));
    if (wrc != 0) return wrc;

    if (delayUs > 0u) {
        const int drc = bus.clock().delayUs(delayUs);
        if (drc != 0) return drc;
    }

    const int cp1 = bus.checkpoint();
    if (cp1 != 0) return cp1;

    std::uint64_t raw = 0;
    const int rrc = bus.msrRead(0u, kMsrPcodeData, raw);
    if (rrc != 0) return rrc;
    dataOut = static_cast<std::uint32_t>(raw & 0xffffffffu);
    return 0;
}

int s05ReadOctvbSupport(R8LowLevelBus &bus, bool &supportedOut, const OcmbLimits &limits) {
    supportedOut = false;
    const OcmbReply rep = s05OcmbTransfer(bus, 0u, 0x80000124u, 0u, true, limits);
    if (rep.error != 0) return rep.error;
    supportedOut = ((~rep.cmdHi) & 1u) != 0u;
    return 0;
}

int s05SetTvbClip(R8LowLevelBus &bus, bool enableClip, const OcmbLimits &limits) {
    // Bit 2: 0 = clip enabled, 1 = clip disabled
    return readModifyWriteOcmb(bus, 0x80000018u, 0x80000019u,
                               enableClip ? 4u : 0u,
                               enableClip ? 0u : 4u,
                               true, 0u, S05ExecutionMode::SafeHardwareWrite, limits);
}

int s05SetRingDownbinDisable(R8LowLevelBus &bus, bool disable,
                             S05ExecutionMode mode, const OcmbLimits &limits) {
    // Bit 1: 1 = disable ring downbin
    return readModifyWriteOcmb(bus, 0x80000018u, 0x80000019u,
                               disable ? 0u : 2u,
                               disable ? 2u : 0u,
                               false, 1000u, mode, limits);
}

int s05SetVoltOptDisable(R8LowLevelBus &bus, bool disable,
                         S05ExecutionMode mode, const OcmbLimits &limits) {
    // Bit 3: 1 = disable TVB voltage optimization
    return readModifyWriteOcmb(bus, 0x80000018u, 0x80000019u,
                               disable ? 0u : 8u,
                               disable ? 8u : 0u,
                               false, 0u, mode, limits);
}

int s05SetPerCoreOverride(R8LowLevelBus &bus, bool enable, const OcmbLimits &limits) {
    // MSR 0x150 RMW 0x80000014 -> 0x80000015, bit 3
    return readModifyWriteOcmb(bus, 0x80000014u, 0x80000015u,
                               enable ? 0u : 8u,
                               enable ? 8u : 0u,
                               true, 0u, S05ExecutionMode::SafeHardwareWrite, limits);
}

int s05ReadIntelBclkOcmb(R8LowLevelBus &bus, double &bclkMhzOut,
                         S05ExecutionMode mode, const OcmbLimits &limits) {
    bclkMhzOut = 0.0;
    if (mode == S05ExecutionMode::SafeHardwareWrite) {
        const OcmbReply rep = s05OcmbTransfer(bus, 0u, 0x80000005u, 0u, true, limits);
        if (rep.error != 0) return rep.error;
        if (rep.status != 0u) return -EIO;
        bclkMhzOut = static_cast<double>(static_cast<float>(rep.dataLo) / 1000.0f);
        return 0;
    }

    // FaithfulElfReplay (0x37e460): write 0x80000005, delayUs(1000), single unpolled Rdmsr
    const OcmbReply wr = s05OcmbTransfer(bus, 0u, 0x80000005u, 0u, false, limits);
    if (wr.error != 0) return wr.error;
    const int drc = bus.clock().delayUs(1000u);
    if (drc != 0) return drc;
    std::uint64_t raw = 0;
    const int rrc = bus.msrRead(0u, kMsrOcMailbox, raw);
    if (rrc != 0) return rrc;
    const std::uint32_t lo32 = static_cast<std::uint32_t>(raw & 0xffffffffu);
    bclkMhzOut = static_cast<double>(static_cast<float>(lo32) / 1000.0f);
    return 0;
}

int s05ReadIntelSocBclk(R8LowLevelBus &bus, std::uint64_t mmioBase, double &bclkMhzOut) {
    bclkMhzOut = 100.0;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;
    std::uint64_t raw = 0;
    const int rc = r8MmioRead(bus, mmioBase, kMmioSocBclkOffset, 4, raw);
    if (rc != 0) return rc;
    const double bclk = static_cast<double>(static_cast<std::uint32_t>(raw & 0xffffffffu)) / 1000.0;
    bclkMhzOut = (bclk < 20.0 || bclk > 700.0) ? 100.0 : bclk;
    return 0;
}

int s05ReadAcDcLoadlineMohm(R8LowLevelBus &bus, double &acMohmOut, double &dcMohmOut) {
    acMohmOut = 0.0;
    dcMohmOut = 0.0;
    std::uint32_t lo32 = 0;
    const int rc = s05PcodeMailboxRead(bus, 0x80000118u, lo32, 1000u);
    if (rc != 0) return rc;
    acMohmOut = static_cast<double>(lo32 & 0xffffu) * kPcodeAcDcScale;
    dcMohmOut = static_cast<double>((lo32 >> 16) & 0xffffu) * kPcodeAcDcScale;
    return 0;
}

void s05DecodeMsr196PllVoltage(std::uint64_t rawMsr196, double &freqMhzOut, int &voltMvOut) {
    const std::uint32_t lo32 = static_cast<std::uint32_t>(rawMsr196 & 0xffffffffu);
    freqMhzOut = static_cast<double>(lo32 & 0xffffu) * 16.67;
    voltMvOut = static_cast<int>(static_cast<double>((lo32 >> 16) & 0xffffu) * 2.5);
}

int s05ReadCorePllRatioVoltage(R8LowLevelBus &bus, unsigned cpu,
                               double &freqMhzOut, int &voltMvOut) {
    freqMhzOut = 0.0;
    voltMvOut = 0;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;
    std::uint64_t raw = 0;
    const int rc = bus.msrRead(cpu, kMsrCorePllVolt, raw);
    if (rc != 0) return rc;
    s05DecodeMsr196PllVoltage(raw, freqMhzOut, voltMvOut);
    return 0;
}

int s05GetNvlOcTurboRatioLimits(R8LowLevelBus &bus, bool isEcore, int cu,
                                std::vector<int> &ratiosOut,
                                std::vector<int> &coreCountsOut,
                                const OcmbLimits &limits) {
    ratiosOut.clear();
    coreCountsOut.clear();
    if (cu < 0 || cu > 1) return -EINVAL;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;

    ratiosOut.reserve(8u);
    coreCountsOut.reserve(8u);
    const std::uint32_t ecoreBit = isEcore ? (1u << 26) : 0u;
    // Raw ELF (0x2c54a3 + 0x2caed8..0x2caf02): [r15+0xe18] = 8 -> ((cu << 8) << 13) & 0xffe000 == (cu << 21)
    const std::uint32_t cuField = ((static_cast<std::uint32_t>(cu) << 8u) << 13u) & 0xffe000u;
    for (std::uint32_t i = 0u; i < 8u; ++i) {
        const std::uint32_t cmdHi = 0x8000002au | ecoreBit | cuField | (i << 8);
        const OcmbReply rep = s05OcmbTransfer(bus, 0u, cmdHi, 0u, true, limits);
        if (rep.error != 0) return rep.error;
        if (rep.status != 0u) return -EIO;
        ratiosOut.push_back(static_cast<int>(rep.dataLo & 0xffu));
        coreCountsOut.push_back(static_cast<int>((rep.dataLo >> 8) & 0xffu));
    }
    return 0;
}

int s05SetNvlOcTurboRatioLimits(R8LowLevelBus &bus, bool isEcore, int cu,
                                const std::vector<int> &ratios,
                                const std::vector<int> &coreCounts,
                                const OcmbLimits &limits) {
    if (cu < 0 || cu > 1 || ratios.size() < 8u || coreCounts.size() < 8u) return -EINVAL;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;

    const std::uint32_t ecoreBit = isEcore ? (1u << 26) : 0u;
    // Raw ELF (0x2c54a3 + 0x24d868..0x24d883): [r15+0xe18] = 8 -> ((cu << 8) << 13) & 0xffe000 == (cu << 21)
    const std::uint32_t cuField = ((static_cast<std::uint32_t>(cu) << 8u) << 13u) & 0xffe000u;
    for (std::uint32_t i = 0u; i < 8u; ++i) {
        const std::uint32_t commitBit = (i == 7u) ? (1u << 28) : 0u;
        const std::uint32_t cmdHi = 0x8000002bu | commitBit | ecoreBit | cuField | (i << 8);
        const std::uint32_t dataLo = (static_cast<std::uint32_t>(ratios[i]) & 0xffu) |
                                     ((static_cast<std::uint32_t>(coreCounts[i]) & 0xffu) << 8);
        const OcmbReply rep = s05OcmbTransfer(bus, 0u, cmdHi, dataLo, true, limits);
        if (rep.error != 0) return rep.error;
        if (rep.status != 0u) return -EIO;
    }
    return 0;
}

int s05SetNvlUfsMinMaxRatio(R8LowLevelBus &bus, unsigned cpu,
                            int minRatio, int maxRatio) {
    if (minRatio < 0 || minRatio > 255 || maxRatio < 0 || maxRatio > 255) return -EINVAL;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;
    std::uint64_t cur = 0u;
    const int rrc = bus.msrRead(cpu, kMsrUncoreRatioLimit, cur);
    if (rrc != 0) return rrc;
    const std::uint64_t next =
        (cur & ~UINT64_C(0xffff)) |
        (static_cast<std::uint64_t>(static_cast<std::uint8_t>(minRatio)) << 8) |
        static_cast<std::uint64_t>(static_cast<std::uint8_t>(maxRatio));
    return bus.msrWrite(cpu, kMsrUncoreRatioLimit, next);
}

int s05WritePerCoreRatioLimits(R8LowLevelBus &bus, S05IntelGen gen, int computeUnit,
                               const std::vector<std::uint32_t> &coreIds,
                               const std::vector<int> &ratios,
                               S05ExecutionMode mode, const OcmbLimits &limits) {
    if (ratios.empty()) return 0;
    if (gen == S05IntelGen::NovaLake && (computeUnit < 0 || computeUnit > 1)) return -EINVAL;
    for (std::size_t i = 0; i < ratios.size(); ++i) {
        if (ratios[i] < 0 || ratios[i] > 255) return -EINVAL;
    }
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;

    for (std::size_t i = 0; i < ratios.size(); ++i) {
        if (ratios[i] <= 0) continue;
        const std::uint32_t ratioByte = static_cast<std::uint32_t>(ratios[i]) & 0xffu;
        if (gen == S05IntelGen::NovaLake) {
            const std::uint32_t cid = (i < coreIds.size())
                                          ? (coreIds[i] & 0x1fffu)
                                          : static_cast<std::uint32_t>(i & 0x1fffu);
            const OcmbReply rd = s05OcmbTransfer(bus, 0u, 0x8000001cu | (cid << 13), 0u, true, limits);
            if (rd.error != 0) return rd.error;
            if (mode == S05ExecutionMode::SafeHardwareWrite && rd.status != 0u) return -EIO;
            const std::uint32_t nextLo = (mode == S05ExecutionMode::SafeHardwareWrite)
                                             ? ((rd.dataLo & ~0xffu) | ratioByte)
                                             : ratioByte;
            const OcmbReply wr = s05OcmbTransfer(bus, 0u, 0x8000001du | (cid << 13), nextLo, true, limits);
            if (wr.error != 0) return wr.error;
            if (mode == S05ExecutionMode::SafeHardwareWrite && wr.status != 0u) return -EIO;
        } else {
            const unsigned cpu = (i < coreIds.size())
                                     ? static_cast<unsigned>(coreIds[i])
                                     : static_cast<unsigned>(i);
            const OcmbReply rd = s05OcmbTransfer(bus, cpu, 0x8000001cu, 0u, true, limits);
            if (rd.error != 0) return rd.error;
            if (mode == S05ExecutionMode::SafeHardwareWrite && rd.status != 0u) return -EIO;
            const std::uint32_t nextLo = (rd.dataLo & ~0xffu) | ratioByte;
            const OcmbReply wr = s05OcmbTransfer(bus, cpu, 0x8000001du, nextLo, true, limits);
            if (wr.error != 0) return wr.error;
            if (mode == S05ExecutionMode::SafeHardwareWrite && wr.status != 0u) return -EIO;
        }
    }
    return 0;
}

// ===========================================================================
// 2. Bit-Exact S11.0.10 VF Offset Codec (Safe vs FaithfulElfReplay)
// ===========================================================================

int s05ElfInvertBits(int mag10) {
    if (mag10 <= 0) return (mag10 == 0) ? -1 : ~mag10;
    const int rawBits = static_cast<int>(std::log2(static_cast<double>(mag10)) + 1.0);
    const unsigned nbits = (rawBits > 0) ? std::min<unsigned>(static_cast<unsigned>(rawBits), 31u) : 0u;
    unsigned u = static_cast<unsigned>(mag10);
    for (unsigned i = 0u; i < nbits; ++i) {
        u ^= (1u << i);
    }
    return static_cast<int>(u);
}

int s05DecodeVfOffsetMv(std::uint32_t lo32, VfCodecVariant variant) {
    const std::uint32_t raw11 = (lo32 >> 21) & 0x7ffu;

    if (variant == VfCodecVariant::SafeExact) {
        const int steps = (raw11 & 0x400u) ? (static_cast<int>(raw11) - 2048)
                                           : static_cast<int>(raw11);
        return static_cast<int>(std::llround(static_cast<double>(steps) * 1000.0 / 1024.0));
    }

    int steps = 0;
    if ((lo32 & 0x80000000u) != 0u) {
        const int mag10 = static_cast<int>((lo32 >> 21) & 0x3ffu);
        const int inv = s05ElfInvertBits(mag10) & 0x3ff;
        steps = ~inv; // -(inv + 1)
    } else {
        steps = static_cast<int>(raw11);
    }

    const std::int64_t num = static_cast<std::int64_t>(steps) * 1000000LL;
    const std::int64_t q = num / 1024000LL;

    if (variant == VfCodecVariant::ElfLegacyCoreTrunc) {
        return static_cast<int>(q);
    }

    // ElfRoundingWithSub1 & ElfRoundingWithCallerP1 share the exact same ELF decode (0x39f377):
    if (num != q * 1024000LL) {
        if (steps >= 0) {
            return static_cast<int>(q + 1LL);
        }
        // ELF bug: cmp edx, -1023999 (0xfff06001); jge add_1 -> 0x7ff (-1 step) flips to +1 mV!
        if (num >= -1023999LL) {
            return static_cast<int>(q + 1LL);
        }
        return static_cast<int>(q - 1LL);
    }
    return static_cast<int>(q);
}

int s05EncodeVfOffsetLo32(int mv, VfCodecVariant variant, std::uint32_t &lo32Out) {
    lo32Out = 0u;

    if (variant == VfCodecVariant::SafeExact) {
        if (mv < -1000 || mv > 999) return -ERANGE;
        const int steps = clampInt(static_cast<int>(std::llround(static_cast<double>(mv) * 1024.0 / 1000.0)),
                                   -1024, 1023);
        const std::uint32_t raw11 = static_cast<std::uint32_t>(steps) & 0x7ffu;
        lo32Out = raw11 << 21;
        return 0;
    }

    if (mv < -2000 || mv > 2000) return -ERANGE;

    int adjMv = mv;
    if (variant == VfCodecVariant::ElfRoundingWithCallerP1 && adjMv > 0) {
        adjMv += 1;
    }

    const std::int64_t scaled = static_cast<std::int64_t>(adjMv) * 1024000LL;
    const std::int64_t v = scaled / 1000000LL;

    if (variant == VfCodecVariant::ElfLegacyCoreTrunc) {
        // Wr_VFPoint_offset (0x382190): mv <= -1 uses (v - 1) & 0x3ff (wraps -1000 mV -> 0xffe00000!)
        if (scaled < -999999LL) {
            const std::uint32_t mag = static_cast<std::uint32_t>((v - 1LL) & 0x3ffLL);
            lo32Out = 0x80000000u | (mag << 21);
        } else {
            const std::uint32_t mag = static_cast<std::uint32_t>(v & 0x3ffLL);
            lo32Out = mag << 21;
        }
        return 0;
    }

    // Other 5 writers (_ring, _percore, _nvl, _percore_nvl, _gnr):
    // Negative branch (scaled < -999999, 0x395a00): masks v & 0x3ff BEFORE subtracting 1.
    // Positive branch (scaled >= -999999, 0x395981): subtracts 1 (if v > 0) BEFORE masking & 0x3ff,
    // so mv=+1000 (ElfRoundingWithSub1) and mv=+999 (ElfRoundingWithCallerP1) encode 0x7fe00000.
    if (scaled < -999999LL) {
        int mag = static_cast<int>(v & 0x3ffLL);
        if (mag > 0) {
            mag -= 1;
        }
        lo32Out = 0x80000000u | (static_cast<std::uint32_t>(mag & 0x3ff) << 21);
    } else {
        const std::int64_t adj = (v > 0) ? (v - 1LL) : v;
        const std::uint32_t mag = static_cast<std::uint32_t>(adj & 0x3ffLL);
        lo32Out = mag << 21;
    }
    return 0;
}

// ===========================================================================
// 3. R8 Launch Routing & Lifecycle Guards (All 3 R8 Deltas)
// ===========================================================================

S05LaunchDecision s05EvaluateOctvbLaunch(S05IntelGen gen, bool octvbSupported, bool isR8Build) {
    S05LaunchDecision d;
    if (isR8Build && gen == S05IntelGen::NovaLake) {
        // R8 Deltas #1 & #2: MainWindow::on_actionOCTVB_triggered (0x90c920) & octvb5::octvb5 (0x6ab6e0)
        // unconditionally open octvb5 on NVL BEFORE checking octvb_support().
        d.opened = true;
        d.primaryWindow = "octvb5";
        d.octvbSupportChecked = false;
        d.nvlMemCfgAllocated = true;
        return d;
    }

    d.octvbSupportChecked = true;
    if (!octvbSupported) {
        d.error = -ENOTSUP;
        d.opened = false;
        d.dialogTitle = "Error";
        d.dialogMessage = "OCTVB Not Supported!";
        return d;
    }

    d.opened = true;
    switch (gen) {
    case S05IntelGen::NovaLake:
        d.primaryWindow = "octvb5";
        d.nvlMemCfgAllocated = true;
        break;
    case S05IntelGen::ArrowLake:
        d.primaryWindow = "octvb4";
        break;
    case S05IntelGen::AdlRplRkl:
        d.primaryWindow = "octvb3";
        break;
    case S05IntelGen::LegacyCml:
        d.primaryWindow = "octvb";
        break;
    case S05IntelGen::SprHedt:
        d.primaryWindow = "octvb3";
        break;
    }
    return d;
}

S05LaunchDecision s05EvaluateVfPointsLaunch(S05IntelGen gen, const OcGateStatus &ocGate,
                                            bool coreNonEmpty, bool ringNonEmpty,
                                            std::uint32_t ocMiscConfigData,
                                            bool ecPresent, bool isVzedcBoard,
                                            bool isR8Build, S05ExecutionMode mode) {
    S05LaunchDecision d;
    if (gen == S05IntelGen::NovaLake) {
        const bool gatePass = (mode == S05ExecutionMode::SafeHardwareWrite)
                                  ? (!ocGate.ocLock && ocGate.ocEnable && ocGate.ocOptIn)
                                  : (!ocGate.ocLock && ocGate.ocEnable);
        if (!gatePass) {
            d.error = -EACCES;
            d.opened = false;
            d.dialogTitle = "Error";
            d.dialogMessage = ocGate.warningText;
            return d;
        }
        d.opened = true;
        d.primaryWindow = "vf_points_nvl";
        d.nvlMemCfgAllocated = true;
        if (ringNonEmpty) {
            d.openedSecondaryRing = true;
            d.secondaryWindow = "vfpoints_ring";
        }
        // R8 Delta #3 (0xa207c0 vs OLD 0xa0c080): R8 removes NVL_ADC_READER in vf_points_nvl
        // unconditionally (uses MSR 0x196 only).
        if (isR8Build) {
            d.usesNvlAdc = false;
        } else {
            d.usesNvlAdc = ((ocMiscConfigData & 0x44u) != 0x44u) && ecPresent && !isVzedcBoard;
        }
        // Hazard #17: vf_points_nvl double-connect bug in ELF vs single-connect in Safe mode
        d.slotDispatchCount = (mode == S05ExecutionMode::SafeHardwareWrite) ? 1u : 2u;
        return d;
    }

    if (coreNonEmpty) {
        d.opened = true;
        d.primaryWindow = (gen == S05IntelGen::ArrowLake) ? "vf_points_arl" : "vfpoints";
    }
    if (ringNonEmpty) {
        d.openedSecondaryRing = true;
        d.secondaryWindow = "vfpoints_ring";
    }
    return d;
}

S05LaunchDecision s05EvaluateVfCurveLaunch(bool isAmd, S05IntelGen gen, const OcGateStatus &ocGate,
                                           std::uint32_t ocMiscConfigData,
                                           bool ecPresent, bool isVzedcBoard,
                                           S05ExecutionMode mode) {
    S05LaunchDecision d;
    if (isAmd) {
        d.error = -ENOTSUP;
        d.opened = false;
        d.dialogTitle = "Error";
        d.dialogMessage = "Not Supported!";
        return d;
    }

    if (gen == S05IntelGen::NovaLake) {
        const bool gatePass = (mode == S05ExecutionMode::SafeHardwareWrite)
                                  ? (!ocGate.ocLock && ocGate.ocEnable && ocGate.ocOptIn)
                                  : (!ocGate.ocLock && ocGate.ocEnable);
        if (!gatePass) {
            d.dialogTitle = "Error";
            d.dialogMessage = ocGate.warningText;
            if (mode == S05ExecutionMode::SafeHardwareWrite) {
                d.error = -EACCES;
                d.opened = false;
                return d;
            }
            // Hazard #19: Faithful ELF only returns if !optin (and get_oc_ok hardcodes optin = true!)
            if (!ocGate.ocOptIn) {
                d.error = -EACCES;
                d.opened = false;
                return d;
            }
        }
        // R8 Contrast (0x8f6680): intel_vf_curve STILL allocates NVL_ADC_READER in R8!
        d.usesNvlAdc = ((ocMiscConfigData & 0x44u) != 0x44u) && ecPresent && !isVzedcBoard;
    }

    d.opened = true;
    d.primaryWindow = "intel_vf_curve";
    return d;
}

int s05PopulateVfPointsNvlGuard(bool hasValidTableWidgets, S05ExecutionMode mode) {
    // Hazard #18: dead populate_vf_points() dereferences null table pointers in ELF.
    if (!hasValidTableWidgets) {
        return (mode == S05ExecutionMode::SafeHardwareWrite) ? -EINVAL : -EFAULT;
    }
    return 0;
}

S05ScrollBarAudit s05AuditOctvbScrollSafety(S05ExecutionMode mode) {
    S05ScrollBarAudit audit;
    if (mode == S05ExecutionMode::SafeHardwareWrite) {
        audit.usesSafeScrollArea = true;
        audit.scrollBarIsNullInElf = true;
        audit.mutatesChildGeometryInPaint = false;
    } else {
        audit.usesSafeScrollArea = false;
        audit.scrollBarIsNullInElf = true;
        audit.mutatesChildGeometryInPaint = true; // Hazard #8 if scrollBar ever non-null
    }
    return audit;
}

// ===========================================================================
// 4. OCTVB Engine (octvb / octvb3 / octvb4 / octvb5 / OCTVB_ARL / OCTVB_NVL)
// ===========================================================================

OctvbBoostPlan s05ComputeOctvbBoost(S05IntelGen gen,
                                    const std::vector<int> &currentTrlRatios,
                                    const std::vector<int> &currentPerCoreRatios,
                                    const std::vector<double> &granularMinusCents,
                                    const OctvbBoostRequest &req) {
    OctvbBoostPlan plan;
    if (gen == S05IntelGen::LegacyCml || gen == S05IntelGen::SprHedt) {
        plan.error = -ENOTSUP;
        plan.dialogTitle = "Error";
        plan.dialogMessage = "OCTVB Boost Not Supported!";
        return plan;
    }
    if (gen == S05IntelGen::NovaLake && (req.computeUnit < 0 || req.computeUnit > 1)) {
        plan.error = -EINVAL;
        return plan;
    }
    if (currentTrlRatios.empty() && currentPerCoreRatios.empty()) {
        plan.error = -EINVAL;
        return plan;
    }

    if (!std::isfinite(req.bclkMhz) || req.bclkMhz < 0.0 ||
        (req.bclkMhz > 0.0 && req.bclkMhz < 20.0) || req.bclkMhz > 700.0) {
        plan.error = -EINVAL;
        return plan;
    }
    for (std::size_t i = 0; i < currentTrlRatios.size(); ++i) {
        if (currentTrlRatios[i] < 0 || currentTrlRatios[i] > 255) {
            plan.error = -EINVAL;
            return plan;
        }
    }
    for (std::size_t i = 0; i < currentPerCoreRatios.size(); ++i) {
        if (currentPerCoreRatios[i] < 0 || currentPerCoreRatios[i] > 255) {
            plan.error = -EINVAL;
            return plan;
        }
    }
    for (std::size_t i = 0; i < granularMinusCents.size(); ++i) {
        if (!std::isfinite(granularMinusCents[i]) ||
            granularMinusCents[i] < -10000.0 || granularMinusCents[i] > 10000.0) {
            plan.error = -EINVAL;
            return plan;
        }
    }

    double bclk = req.bclkMhz;
    if (gen == S05IntelGen::NovaLake) {
        if (bclk <= 0.0 || bclk > 600.0 ||
            (req.kind == OctvbBoostRequest::Kind::UntilMhz && bclk > 99.0 && bclk < 101.0)) {
            bclk = 100.0;
        }
    } else {
        if (bclk <= 0.0 ||
            (req.kind == OctvbBoostRequest::Kind::UntilMhz && bclk > 99.0 && bclk < 101.0)) {
            bclk = 100.0;
        }
    }
    plan.normalizedBclkMhz = bclk;

    if (req.kind == OctvbBoostRequest::Kind::UntilMhz) {
        if (!std::isfinite(req.targetMhz) || req.targetMhz <= 0.0) {
            plan.error = -EINVAL;
            plan.dialogTitle = "Error";
            plan.dialogMessage = "No Target!";
            return plan;
        }
        if (req.targetMhz > 20000.0) {
            plan.error = -EINVAL;
            plan.dialogTitle = "Error";
            plan.dialogMessage = "Target Out of Range!";
            return plan;
        }
    }

    plan.newTrlRatios = currentTrlRatios;
    plan.newPerCoreRatios = currentPerCoreRatios;

    // -----------------------------------------------------------------------
    // octvb3 (ADL / RPL / RKL)
    // -----------------------------------------------------------------------
    if (gen == S05IntelGen::AdlRplRkl) {
        if (currentTrlRatios.empty()) {
            plan.error = -EINVAL;
            return plan;
        }
        const double offset = req.isRpl ? 30.0 : 0.0;
        int delta = 0;
        int binsA = 0;
        int binsB = 0;
        bool useFixedTempB = false;
        int fixedTempB = 115;

        if (req.kind == OctvbBoostRequest::Kind::Plus1) {
            delta = 1;
            binsA = 1;
            binsB = 0;
            useFixedTempB = true;
            fixedTempB = 115;
        } else if (req.kind == OctvbBoostRequest::Kind::Plus2) {
            delta = 2;
            binsA = 1;
            binsB = 1;
        } else {
            const int targetRatio = clampDoubleToInt(req.targetMhz / bclk, 0, 1000);
            if (targetRatio <= currentTrlRatios[0]) {
                plan.error = -EALREADY;
                plan.dialogTitle = "Info";
                plan.dialogMessage = "No Need!";
                return plan;
            }
            delta = targetRatio - currentTrlRatios[0];
            binsA = (delta + 1) / 2;
            binsB = delta - binsA;
            if (delta <= 1) {
                useFixedTempB = true;
                fixedTempB = 127;
            }
        }

        for (std::size_t i = 0; i < plan.newTrlRatios.size(); ++i) {
            if (plan.newTrlRatios[i] > 0) plan.newTrlRatios[i] += delta;
        }
        for (std::size_t i = 0; i < plan.newPerCoreRatios.size(); ++i) {
            if (plan.newPerCoreRatios[i] > 0) plan.newPerCoreRatios[i] += delta;
        }

        for (std::size_t i = 0; i < plan.newTrlRatios.size(); ++i) {
            if (plan.newTrlRatios[i] <= 0) continue;
            const double freq = static_cast<double>(plan.newTrlRatios[i]) * bclk;
            OctvbEntry e;
            e.index = static_cast<int>(i + 1u);
            e.ratio = plan.newTrlRatios[i];
            e.tempA = clampDoubleToInt(offset + 409.928569 - freq * 0.061429 -
                                       static_cast<double>(i + 1u) * 4.0, 0, 115);
            e.binsA = binsA;
            e.tempB = useFixedTempB
                          ? fixedTempB
                          : clampDoubleToInt(offset + 420.0 - freq * 0.061429 -
                                             static_cast<double>(i + 1u) * 4.0, 0, 127);
            e.binsB = binsB;
            plan.entries.push_back(e);
        }
        plan.dialogTitle = "Settings";
        plan.dialogMessage = "Applied";
        return plan;
    }

    // -----------------------------------------------------------------------
    // octvb4 (Arrow Lake / OCTVB_ARL)
    // -----------------------------------------------------------------------
    if (gen == S05IntelGen::ArrowLake) {
        if (currentTrlRatios.empty()) {
            plan.error = -EINVAL;
            return plan;
        }
        int trlDelta = 0;
        int pcDelta = 0;
        int binsA = 0;
        int binsB = 0;
        bool disabledTempB = false;

        if (req.kind == OctvbBoostRequest::Kind::Plus1) {
            // Hazard #6 (octvb4_plus1_boost_adds_2_to_1ad):
            // Faithful adds +2 to Rd1AD while +1 to per-core; Safe fixes both to +1.
            trlDelta = (req.mode == S05ExecutionMode::FaithfulElfReplay) ? 2 : 1;
            pcDelta = 1;
            binsA = 1;
            binsB = 0;
            disabledTempB = true;
        } else if (req.kind == OctvbBoostRequest::Kind::Plus2) {
            trlDelta = 2;
            pcDelta = 2;
            binsA = 1;
            binsB = 1;
        } else {
            const int targetRatio = clampDoubleToInt(req.targetMhz / bclk, 0, 1000);
            if (targetRatio <= currentTrlRatios[0]) {
                plan.error = -EALREADY;
                plan.dialogTitle = "Info";
                plan.dialogMessage = "No Need!";
                return plan;
            }
            trlDelta = targetRatio - currentTrlRatios[0];
            pcDelta = trlDelta;
            binsA = (trlDelta + 1) / 2;
            binsB = trlDelta - binsA;
            disabledTempB = (trlDelta <= 1);
        }

        for (std::size_t i = 0; i < plan.newTrlRatios.size(); ++i) {
            if (plan.newTrlRatios[i] > 0) plan.newTrlRatios[i] += trlDelta;
        }
        for (std::size_t i = 0; i < plan.newPerCoreRatios.size(); ++i) {
            if (plan.newPerCoreRatios[i] > 0) plan.newPerCoreRatios[i] += pcDelta;
        }

        const int tempACap = (req.mode == S05ExecutionMode::SafeHardwareWrite) ? 100 : 105;
        for (std::size_t i = 0; i < plan.newTrlRatios.size(); ++i) {
            if (plan.newTrlRatios[i] <= 0) continue;
            const double freq = static_cast<double>(plan.newTrlRatios[i]) * bclk;
            OctvbEntry e;
            e.index = static_cast<int>(i);
            e.ratio = plan.newTrlRatios[i];
            e.tempA = clampDoubleToInt(30.0 + 405.928569 - freq * 0.061429 -
                                       static_cast<double>(i + 1u) * 4.0, 0, tempACap);
            e.binsA = binsA;
            e.tempB = disabledTempB
                          ? 105
                          : clampDoubleToInt(30.0 + 416.0 - freq * 0.061429 -
                                             static_cast<double>(i + 1u) * 4.0, 0, 105);
            e.binsB = binsB;
            plan.entries.push_back(e);
        }
        plan.dialogTitle = "Settings";
        plan.dialogMessage = "Applied";
        return plan;
    }

    // -----------------------------------------------------------------------
    // octvb5 (Nova Lake / OCTVB_NVL)
    // -----------------------------------------------------------------------
    if (req.kind == OctvbBoostRequest::Kind::Plus1 || req.kind == OctvbBoostRequest::Kind::Plus2) {
        const bool isPlus2 = (req.kind == OctvbBoostRequest::Kind::Plus2);
        const int delta = isPlus2 ? 2 : 1;

        // Hazard #7 (octvb5_plus2_boost_forgets_to_update_cu_ratios):
        // Faithful +2 leaves ratios_cu unmodified; Safe updates ratios_cu by +2!
        const bool updateCuTrl = !(isPlus2 && req.mode == S05ExecutionMode::FaithfulElfReplay);
        if (updateCuTrl) {
            for (std::size_t i = 0; i < plan.newTrlRatios.size(); ++i) {
                if (plan.newTrlRatios[i] > 0) plan.newTrlRatios[i] += delta;
            }
        }
        for (std::size_t i = 0; i < plan.newPerCoreRatios.size(); ++i) {
            if (plan.newPerCoreRatios[i] > 0) plan.newPerCoreRatios[i] += delta;
        }

        const std::size_t nRows = std::min<std::size_t>(plan.newTrlRatios.size(), 8u);
        const int tempACap = (req.mode == S05ExecutionMode::SafeHardwareWrite) ? 100 : 105;
        for (std::size_t i = 0; i < nRows; ++i) {
            if (plan.newTrlRatios[i] <= 0) continue;
            const int effectiveRatio = updateCuTrl ? plan.newTrlRatios[i] : (plan.newTrlRatios[i] + delta);
            const double freq = static_cast<double>(effectiveRatio) * bclk;
            OctvbEntry e;
            e.index = static_cast<int>(i);
            e.ratio = plan.newTrlRatios[i];
            e.computeUnit = req.computeUnit;
            e.tempA = clampDoubleToInt(30.0 + 405.928569 - freq * 0.061429 -
                                       static_cast<double>(i + 1u) * 4.0, 0, tempACap);
            e.binsA = 1;
            e.tempB = isPlus2
                          ? clampDoubleToInt(30.0 + 416.0 - freq * 0.061429 -
                                             static_cast<double>(i + 1u) * 4.0, 0, 105)
                          : 105;
            e.binsB = isPlus2 ? 1 : 0;
            plan.entries.push_back(e);
        }
        plan.dialogTitle = "Settings";
        plan.dialogMessage = "Applied";
        return plan;
    }

    // octvb5 Boost Until This MHz-> (0x6af9e0): 3-tier piecewise curve (<6050 / 6050..6150 / >=6150)
    const std::vector<int> &srcCores = !currentPerCoreRatios.empty() ? currentPerCoreRatios : currentTrlRatios;
    struct CoreEff {
        std::size_t origIdx;
        double effRatio;
    };
    std::vector<CoreEff> sortedCores;
    sortedCores.reserve(srcCores.size());
    for (std::size_t i = 0; i < srcCores.size(); ++i) {
        const double minusCents = (i < granularMinusCents.size()) ? granularMinusCents[i] : 0.0;
        sortedCores.push_back(CoreEff{i, static_cast<double>(srcCores[i]) - minusCents / 100.0});
    }
    std::stable_sort(sortedCores.begin(), sortedCores.end(),
                     [](const CoreEff &a, const CoreEff &b) { return a.effRatio > b.effRatio; });

    const double maxFreq = sortedCores[0].effRatio * bclk;
    if (req.targetMhz < maxFreq) {
        plan.error = -EALREADY;
        plan.dialogTitle = "Info";
        plan.dialogMessage = "No Need!";
        return plan;
    }

    const int targetRatio = clampDoubleToInt(req.targetMhz / bclk, 0, 1000);
    const int baseTopRatio = clampDoubleToInt(sortedCores[0].effRatio, 0, 1000);
    const int delta = std::max(0, targetRatio - baseTopRatio);

    for (std::size_t i = 0; i < plan.newTrlRatios.size(); ++i) {
        if (plan.newTrlRatios[i] > 0) plan.newTrlRatios[i] += delta;
    }
    for (std::size_t i = 0; i < plan.newPerCoreRatios.size(); ++i) {
        if (plan.newPerCoreRatios[i] > 0) plan.newPerCoreRatios[i] += delta;
    }

    const std::size_t nRows = std::min<std::size_t>(sortedCores.size(), 8u);
    for (std::size_t idx = 0; idx < nRows; ++idx) {
        const double boostedEff = sortedCores[idx].effRatio + static_cast<double>(delta);
        const double freq = (idx == 0u && req.targetMhz > boostedEff * bclk)
                                ? req.targetMhz
                                : (boostedEff * bclk);
        double base = 405.928569;
        if (freq >= 6150.0) {
            base = 396.0;
        } else if (freq >= 6050.0) {
            base = 400.0;
        }
        const double curveCore = base - freq * 0.061429 - static_cast<double>(idx) * 4.0;
        const double tA = std::max(0.0, std::min(100.0, curveCore + 10.0));
        double tB = curveCore + 20.0;
        const int intA = clampDoubleToInt(tA, 0, 100);
        const int rawIntB = clampDoubleToInt(tB, 0, 105);
        if (tB > 100.0 || rawIntB == intA) {
            tB = std::min(105.0, tA + 5.0);
        }
        tB = std::max(0.0, std::min(105.0, tB));

        OctvbEntry e;
        e.index = static_cast<int>(idx);
        e.ratio = roundDoubleToIntClamped(boostedEff, 0, 1000);
        e.computeUnit = req.computeUnit;
        e.tempA = intA;
        e.tempB = clampDoubleToInt(tB, 0, 105);
        e.binsA = (delta > 0) ? ((delta + 1) / 2) : 0;
        e.binsB = (delta > 0) ? (delta - e.binsA) : 0;
        plan.entries.push_back(e);
    }

    // Hazard #9 (octvb5_btn7_no_applied_popup): Faithful returns silently without popup.
    if (req.mode == S05ExecutionMode::SafeHardwareWrite) {
        plan.dialogTitle = "Settings";
        plan.dialogMessage = "Applied";
    }
    return plan;
}

int s05ReadOctvb(R8LowLevelBus &bus, S05IntelGen gen, int selectorIdx, int computeUnit,
                 const std::vector<std::uint32_t> &nvlCoreIds,
                 std::vector<OctvbEntry> &out, const OcmbLimits &limits) {
    out.clear();
    if (selectorIdx < 0) return -EINVAL;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;

    std::vector<int> trlRatios(8u, 0);
    std::uint64_t raw1ad = 0;
    if (bus.msrRead(0u, kMsrTurboRatioLimit, raw1ad) == 0) {
        trlRatios = unpackOctetRatios(raw1ad);
    }

    if (gen == S05IntelGen::LegacyCml) {
        for (int idx = 1; idx <= 10; ++idx) {
            const std::uint32_t cmdHi = 0x80000024u | ((static_cast<std::uint32_t>(idx) & 0xffu) << 8);
            const OcmbReply rep = s05OcmbTransfer(bus, 0u, cmdHi, 0u, true, limits);
            if (rep.error != 0) return rep.error;
            if (rep.status != 0u) break;
            OctvbEntry e;
            e.index = idx;
            e.ratio = (idx <= 8) ? trlRatios[static_cast<std::size_t>(idx - 1)] : 0;
            e.binsB = static_cast<int>((rep.dataLo >> 24) & 0xffu);
            e.tempB = static_cast<int>((rep.dataLo >> 16) & 0xffu);
            e.tempA = static_cast<int>((rep.dataLo >> 8) & 0xffu);
            e.binsA = static_cast<int>(rep.dataLo & 0xffu);
            out.push_back(e);
        }
        return 0;
    }

    if (gen == S05IntelGen::AdlRplRkl) {
        if (selectorIdx == 0) {
            for (int idx = 1; idx <= 10; ++idx) {
                const std::uint32_t cmdHi = 0x80000024u | ((static_cast<std::uint32_t>(idx) & 0xffu) << 8);
                const OcmbReply rep = s05OcmbTransfer(bus, 0u, cmdHi, 0u, true, limits);
                if (rep.error != 0) return rep.error;
                if (rep.status != 0u) break;
                OctvbEntry e;
                e.index = idx;
                e.ratio = (idx <= 8) ? trlRatios[static_cast<std::size_t>(idx - 1)] : 0;
                e.binsB = static_cast<int>((rep.dataLo >> 24) & 0xffu);
                e.tempB = static_cast<int>((rep.dataLo >> 16) & 0xffu);
                e.tempA = static_cast<int>((rep.dataLo >> 8) & 0xffu);
                e.binsA = static_cast<int>(rep.dataLo & 0xffu);
                out.push_back(e);
            }
            return 0;
        }
        const std::uint32_t core = static_cast<std::uint32_t>(selectorIdx - 1);
        const std::uint32_t cmdHi = 0x80000024u | ((core & 0xffu) << 16);
        const OcmbReply rep = s05OcmbTransfer(bus, 0u, cmdHi, 0u, true, limits);
        if (rep.error != 0) return rep.error;
        if (rep.status != 0u) return -EIO;
        OctvbEntry e;
        e.index = static_cast<int>(core);
        e.binsB = static_cast<int>((rep.dataLo >> 24) & 0xffu);
        e.tempB = static_cast<int>((rep.dataLo >> 16) & 0xffu);
        e.tempA = static_cast<int>((rep.dataLo >> 8) & 0xffu);
        e.binsA = static_cast<int>(rep.dataLo & 0xffu);
        out.push_back(e);
        return 0;
    }

    if (gen == S05IntelGen::ArrowLake) {
        if (selectorIdx == 0) {
            const std::size_t maxCount = nvlCoreIds.empty() ? 10u : std::min<std::size_t>(nvlCoreIds.size(), 10u);
            for (std::size_t i = 0; i < maxCount; ++i) {
                const std::uint32_t trlIdx = nvlCoreIds.empty() ? static_cast<std::uint32_t>(i) : nvlCoreIds[i];
                const OcmbReply repA = s05OcmbTransfer(bus, 0u, 0x80000124u | ((trlIdx & 0xffu) << 16), 0u, true, limits);
                if (repA.error != 0) return repA.error;
                if (repA.status != 0u) break;
                const OcmbReply repB = s05OcmbTransfer(bus, 0u, 0x80001124u | ((trlIdx & 0xffu) << 16), 0u, true, limits);
                if (repB.error != 0) return repB.error;
                if (repB.status != 0u) break;
                OctvbEntry e;
                e.index = static_cast<int>(trlIdx);
                e.ratio = (i < 8u) ? trlRatios[i] : 0;
                e.tempA = static_cast<int>(repA.dataLo & 0xffu);
                e.binsA = static_cast<int>((repA.dataLo >> 8) & 0xffu);
                e.tempB = static_cast<int>(repB.dataLo & 0xffu);
                e.binsB = static_cast<int>((repB.dataLo >> 8) & 0xffu);
                out.push_back(e);
            }
            return 0;
        }
        const std::size_t ci = static_cast<std::size_t>(selectorIdx - 1);
        const std::uint32_t coreId = (ci < nvlCoreIds.size()) ? nvlCoreIds[ci] : static_cast<std::uint32_t>(ci);
        const OcmbReply repA = s05OcmbTransfer(bus, 0u, 0x80000024u | ((coreId & 0xffu) << 16), 0u, true, limits);
        if (repA.error != 0) return repA.error;
        if (repA.status != 0u) return -EIO;
        const OcmbReply repB = s05OcmbTransfer(bus, 0u, 0x80001024u | ((coreId & 0xffu) << 16), 0u, true, limits);
        if (repB.error != 0) return repB.error;
        if (repB.status != 0u) return -EIO;
        OctvbEntry e;
        e.index = static_cast<int>(coreId);
        e.tempA = static_cast<int>(repA.dataLo & 0xffu);
        e.binsA = static_cast<int>((repA.dataLo >> 8) & 0xffu);
        e.tempB = static_cast<int>(repB.dataLo & 0xffu);
        e.binsB = static_cast<int>((repB.dataLo >> 8) & 0xffu);
        out.push_back(e);
        return 0;
    }

    if (gen == S05IntelGen::SprHedt) {
        return -ENOTSUP;
    }

    // NovaLake (OCTVB_NVL)
    if (computeUnit < 0 || computeUnit > 1) return -EINVAL;
    if (selectorIdx == 0) {
        const std::uint32_t baseA = (computeUnit == 0) ? 0x84000024u : 0x84200024u;
        const std::uint32_t baseB = (computeUnit == 0) ? 0x94000024u : 0x94200024u;
        for (std::uint32_t i = 0u; i < 8u; ++i) {
            const OcmbReply repA = s05OcmbTransfer(bus, 0u, baseA | ((i & 0x1fu) << 8), 0u, true, limits);
            if (repA.error != 0) return repA.error;
            if (repA.status != 0u) break;
            const OcmbReply repB = s05OcmbTransfer(bus, 0u, baseB | ((i & 0x1fu) << 8), 0u, true, limits);
            if (repB.error != 0) return repB.error;
            if (repB.status != 0u) break;
            OctvbEntry e;
            e.index = static_cast<int>(i);
            e.computeUnit = computeUnit;
            e.tempA = static_cast<int>(repA.dataLo & 0xffu);
            e.binsA = static_cast<int>((repA.dataLo >> 8) & 0xffu);
            e.tempB = static_cast<int>(repB.dataLo & 0xffu);
            e.binsB = static_cast<int>((repB.dataLo >> 8) & 0xffu);
            out.push_back(e);
        }
        return 0;
    }

    const std::size_t idx = static_cast<std::size_t>(selectorIdx - 1);
    if (idx >= nvlCoreIds.size()) return -EINVAL;
    const std::uint32_t cid = nvlCoreIds[idx] & 0x1fffu;
    const OcmbReply repA = s05OcmbTransfer(bus, 0u, 0x80000024u | (cid << 13), 0u, true, limits);
    if (repA.error != 0) return repA.error;
    if (repA.status != 0u) return -EIO;
    const OcmbReply repB = s05OcmbTransfer(bus, 0u, 0x90000024u | (cid << 13), 0u, true, limits);
    if (repB.error != 0) return repB.error;
    if (repB.status != 0u) return -EIO;
    OctvbEntry e;
    e.index = static_cast<int>(cid);
    e.computeUnit = computeUnit;
    e.tempA = static_cast<int>(repA.dataLo & 0xffu);
    e.binsA = static_cast<int>((repA.dataLo >> 8) & 0xffu);
    e.tempB = static_cast<int>(repB.dataLo & 0xffu);
    e.binsB = static_cast<int>((repB.dataLo >> 8) & 0xffu);
    out.push_back(e);
    return 0;
}

int s05WriteOctvb(R8LowLevelBus &bus, S05IntelGen gen, int selectorIdx, int computeUnit,
                  const std::vector<std::uint32_t> &nvlCoreIds,
                  const std::vector<OctvbEntry> &entries,
                  S05ExecutionMode mode, const OcmbLimits &limits) {
    if (selectorIdx < 0 || entries.empty()) return -EINVAL;

    if (mode == S05ExecutionMode::SafeHardwareWrite) {
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].tempA < 0 || entries[i].tempB < 0 ||
                entries[i].binsA < 0 || entries[i].binsB < 0) {
                return -EINVAL;
            }
        }
    }
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;

    // -----------------------------------------------------------------------
    // LegacyCml (Wr_octvb_vec @ 0x397d90)
    // -----------------------------------------------------------------------
    if (gen == S05IntelGen::LegacyCml) {
        std::size_t count = entries.size();
        if (mode == S05ExecutionMode::FaithfulElfReplay) {
            // Hazard #3: hardcoded 0..7 throws std::out_of_range on <8, drops rows 8..9
            if (entries.size() < 8u) return -ERANGE;
            count = 8u;
        } else if (entries.size() > 10u) {
            return -EINVAL;
        }

        for (std::size_t i = 0; i < count; ++i) {
            const OctvbEntry &e = entries[i];
            const int rowIdx = e.index > 0 ? e.index : static_cast<int>(i + 1u);
            const int tempA = clampInt(e.tempA, 0, 0x73);
            // Hazard #4: Wr_octvb_vec omits row[1] (binsB)
            const std::uint32_t dataLo = ((static_cast<std::uint32_t>(e.tempB) & 0xffu) << 16) |
                                         ((static_cast<std::uint32_t>(tempA) & 0xffu) << 8) |
                                         (static_cast<std::uint32_t>(e.binsA) & 0xffu);
            const std::uint32_t cmdHi = 0x80000025u | ((static_cast<std::uint32_t>(rowIdx) & 0xffu) << 8);
            const OcmbReply rep = s05OcmbTransfer(bus, 0u, cmdHi, dataLo, true, limits);
            if (rep.error != 0) return rep.error;
            if (mode == S05ExecutionMode::SafeHardwareWrite && rep.status != 0u) return -EIO;
        }
        return 0;
    }

    // -----------------------------------------------------------------------
    // AdlRplRkl (Wr_octvb_vec2 @ 0x397f70 / Wr_octvb_vec3 @ 0x37e710)
    // -----------------------------------------------------------------------
    if (gen == S05IntelGen::AdlRplRkl) {
        if (selectorIdx == 0) {
            std::size_t count = entries.size();
            if (mode == S05ExecutionMode::FaithfulElfReplay) {
                if (entries.size() < 8u) return -ERANGE;
                count = 8u;
            } else if (entries.size() > 10u) {
                return -EINVAL;
            }

            for (std::size_t i = 0; i < count; ++i) {
                const OctvbEntry &e = entries[i];
                const int rowIdx = e.index > 0 ? e.index : static_cast<int>(i + 1u);
                const int tempA = clampInt(e.tempA, 0, 0x73);
                const std::uint32_t dataLo = ((static_cast<std::uint32_t>(e.binsB) & 0xffu) << 24) |
                                             ((static_cast<std::uint32_t>(e.tempB) & 0xffu) << 16) |
                                             ((static_cast<std::uint32_t>(tempA) & 0xffu) << 8) |
                                             (static_cast<std::uint32_t>(e.binsA) & 0xffu);
                const std::uint32_t cmdHi = 0x80000025u | ((static_cast<std::uint32_t>(rowIdx) & 0xffu) << 8);
                const OcmbReply rep1 = s05OcmbTransfer(bus, 0u, cmdHi, dataLo, true, limits);
                if (rep1.error != 0) return rep1.error;
                if (mode == S05ExecutionMode::SafeHardwareWrite && rep1.status != 0u) return -EIO;

                if (mode == S05ExecutionMode::FaithfulElfReplay) {
                    // Hazard #5: Wr_octvb_vec2 double-writes identical command with 3000 us sleep
                    const int drc = bus.clock().delayUs(3000u);
                    if (drc != 0) return drc;
                    const OcmbReply rep2 = s05OcmbTransfer(bus, 0u, cmdHi, dataLo, true, limits);
                    if (rep2.error != 0) return rep2.error;
                }
            }
            return 0;
        }

        // Per-core single write (Wr_octvb_vec3 @ 0x37e710)
        const OctvbEntry &e = entries[0];
        const std::uint32_t core = (selectorIdx == 1) ? 0u : static_cast<std::uint32_t>(selectorIdx - 1);
        const int tempA = clampInt(e.tempA, 0, 0x73);
        const std::uint32_t dataLo = ((static_cast<std::uint32_t>(e.binsB) & 0xffu) << 24) |
                                     ((static_cast<std::uint32_t>(e.tempB) & 0xffu) << 16) |
                                     ((static_cast<std::uint32_t>(tempA) & 0xffu) << 8) |
                                     (static_cast<std::uint32_t>(e.binsA) & 0xffu);
        const std::uint32_t cmdHi = 0x80000025u | ((core & 0xffu) << 16);
        const bool poll = (mode == S05ExecutionMode::SafeHardwareWrite);
        const OcmbReply rep = s05OcmbTransfer(bus, 0u, cmdHi, dataLo, poll, limits);
        if (rep.error != 0) return rep.error;
        if (poll && rep.status != 0u) return -EIO;
        return 0;
    }

    // -----------------------------------------------------------------------
    // ArrowLake (OCTVB_ARL::set_trl / set_percore)
    // -----------------------------------------------------------------------
    if (gen == S05IntelGen::ArrowLake) {
        // Hazard #2: OCTVB_ARL::set_* omit RUN_BUSY polling in ELF; Safe enforces polling!
        const bool poll = (mode == S05ExecutionMode::SafeHardwareWrite);
        if (selectorIdx == 0) {
            if (mode == S05ExecutionMode::SafeHardwareWrite && entries.size() > 10u) return -EINVAL;
            for (std::size_t i = 0; i < entries.size(); ++i) {
                const OctvbEntry &e = entries[i];
                const std::uint32_t trlIdx = (e.index >= 0) ? static_cast<std::uint32_t>(e.index)
                                                            : static_cast<std::uint32_t>(i);
                const int tempA = clampInt(e.tempA, 0, 100);
                int tempB = clampInt(e.tempB, 0, 105);
                if (mode == S05ExecutionMode::SafeHardwareWrite && (e.binsB > 0 || tempB > 0) && tempB < tempA) {
                    tempB = tempA;
                }
                const std::uint32_t loA = ((static_cast<std::uint32_t>(e.binsA) & 0xffu) << 8) |
                                          (static_cast<std::uint32_t>(tempA) & 0xffu);
                const std::uint32_t loB = ((static_cast<std::uint32_t>(e.binsB) & 0xffu) << 8) |
                                          (static_cast<std::uint32_t>(tempB) & 0xffu);

                const OcmbReply repA = s05OcmbTransfer(bus, 0u, 0x80000125u | ((trlIdx & 0xffu) << 16), loA, poll, limits);
                if (repA.error != 0) return repA.error;
                if (poll && repA.status != 0u) return -EIO;

                const OcmbReply repB = s05OcmbTransfer(bus, 0u, 0x80001125u | ((trlIdx & 0xffu) << 16), loB, poll, limits);
                if (repB.error != 0) return repB.error;
                if (poll && repB.status != 0u) return -EIO;
            }
            return 0;
        }

        const OctvbEntry &e = entries[0];
        const std::size_t ci = static_cast<std::size_t>(selectorIdx - 1);
        const std::uint32_t coreId = (ci < nvlCoreIds.size()) ? nvlCoreIds[ci] : static_cast<std::uint32_t>(ci);
        const int tempA = clampInt(e.tempA, 0, 100);
        int tempB = clampInt(e.tempB, 0, 105);
        if (mode == S05ExecutionMode::SafeHardwareWrite && (e.binsB > 0 || tempB > 0) && tempB < tempA) {
            tempB = tempA;
        }
        const std::uint32_t loA = ((static_cast<std::uint32_t>(e.binsA) & 0xffu) << 8) |
                                  (static_cast<std::uint32_t>(tempA) & 0xffu);
        const std::uint32_t loB = ((static_cast<std::uint32_t>(e.binsB) & 0xffu) << 8) |
                                  (static_cast<std::uint32_t>(tempB) & 0xffu);

        const OcmbReply repA = s05OcmbTransfer(bus, 0u, 0x80000025u | ((coreId & 0xffu) << 16), loA, poll, limits);
        if (repA.error != 0) return repA.error;
        if (poll && repA.status != 0u) return -EIO;

        const OcmbReply repB = s05OcmbTransfer(bus, 0u, 0x80001025u | ((coreId & 0xffu) << 16), loB, poll, limits);
        if (repB.error != 0) return repB.error;
        if (poll && repB.status != 0u) return -EIO;
        return 0;
    }

    if (gen == S05IntelGen::SprHedt) {
        return -ENOTSUP;
    }

    // -----------------------------------------------------------------------
    // NovaLake (OCTVB_NVL::set_trl / set_percore)
    // -----------------------------------------------------------------------
    if (computeUnit < 0 || computeUnit > 1) return -EINVAL;
    if (selectorIdx == 0) {
        if (entries.size() > 8u) return -EINVAL;
        const std::uint32_t baseA = (computeUnit == 0) ? 0x84000025u : 0x84200025u;
        const std::uint32_t baseB = (computeUnit == 0) ? 0x94000025u : 0x94200025u;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const OctvbEntry &e = entries[i];
            const std::uint32_t idx = (e.index >= 0 && e.index < 8)
                                          ? static_cast<std::uint32_t>(e.index)
                                          : static_cast<std::uint32_t>(i);
            const int tempA = clampInt(e.tempA, 0, 100);
            int tempB = clampInt(e.tempB, 0, 105);
            if (mode == S05ExecutionMode::SafeHardwareWrite && (e.binsB > 0 || tempB > 0) && tempB < tempA) {
                tempB = tempA;
            }
            const std::uint32_t loA = ((static_cast<std::uint32_t>(e.binsA) & 0xffu) << 8) |
                                      (static_cast<std::uint32_t>(tempA) & 0xffu);
            const std::uint32_t loB = ((static_cast<std::uint32_t>(e.binsB) & 0xffu) << 8) |
                                      (static_cast<std::uint32_t>(tempB) & 0xffu);

            const OcmbReply repA = s05OcmbTransfer(bus, 0u, baseA | ((idx & 0x1fu) << 8), loA, true, limits);
            if (repA.error != 0) return repA.error;
            if (mode == S05ExecutionMode::SafeHardwareWrite && repA.status != 0u) return -EIO;

            const OcmbReply repB = s05OcmbTransfer(bus, 0u, baseB | ((idx & 0x1fu) << 8), loB, true, limits);
            if (repB.error != 0) return repB.error;
            if (mode == S05ExecutionMode::SafeHardwareWrite && repB.status != 0u) return -EIO;
        }
        return 0;
    }

    const std::size_t idx = static_cast<std::size_t>(selectorIdx - 1);
    if (idx >= nvlCoreIds.size()) return -EINVAL;
    const std::uint32_t cid = nvlCoreIds[idx] & 0x1fffu;
    const OctvbEntry &e = entries[0];
    const int tempA = clampInt(e.tempA, 0, 100);
    int tempB = clampInt(e.tempB, 0, 105);
    if (mode == S05ExecutionMode::SafeHardwareWrite && (e.binsB > 0 || tempB > 0) && tempB < tempA) {
        tempB = tempA;
    }
    const std::uint32_t loA = ((static_cast<std::uint32_t>(e.binsA) & 0xffu) << 8) |
                              (static_cast<std::uint32_t>(tempA) & 0xffu);
    const std::uint32_t loB = ((static_cast<std::uint32_t>(e.binsB) & 0xffu) << 8) |
                              (static_cast<std::uint32_t>(tempB) & 0xffu);

    const OcmbReply repA = s05OcmbTransfer(bus, 0u, 0x80000025u | (cid << 13), loA, true, limits);
    if (repA.error != 0) return repA.error;
    if (mode == S05ExecutionMode::SafeHardwareWrite && repA.status != 0u) return -EIO;

    const OcmbReply repB = s05OcmbTransfer(bus, 0u, 0x90000025u | (cid << 13), loB, true, limits);
    if (repB.error != 0) return repB.error;
    if (mode == S05ExecutionMode::SafeHardwareWrite && repB.status != 0u) return -EIO;
    return 0;
}

int s05WriteOctvbArlGlobal2(R8LowLevelBus &bus, bool isTrl,
                            const std::vector<std::uint32_t> &ids,
                            int globalTempA, int globalTempB,
                            const std::vector<int> &binsA,
                            const std::vector<int> &binsB,
                            S05ExecutionMode mode, const OcmbLimits &limits) {
    if (ids.empty() || binsA.size() < ids.size() || binsB.size() < ids.size()) return -EINVAL;
    if (mode == S05ExecutionMode::SafeHardwareWrite && (globalTempA < 0 || globalTempB < 0)) return -EINVAL;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;

    // Hazard #10: set_percore2/set_trl2 clamp scalar tempB to 100 in ELF vs 105 in Safe.
    const int tempA = clampInt(globalTempA, 0, 100);
    const int tempBCap = (mode == S05ExecutionMode::SafeHardwareWrite) ? 105 : 100;
    int tempB = clampInt(globalTempB, 0, tempBCap);
    if (mode == S05ExecutionMode::SafeHardwareWrite && tempB < tempA) {
        tempB = tempA;
    }

    const bool poll = (mode == S05ExecutionMode::SafeHardwareWrite);
    const std::uint32_t baseA = isTrl ? 0x80000125u : 0x80000025u;
    const std::uint32_t baseB = isTrl ? 0x80001125u : 0x80001025u;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const std::uint32_t loA = ((static_cast<std::uint32_t>(binsA[i]) & 0xffu) << 8) |
                                  (static_cast<std::uint32_t>(tempA) & 0xffu);
        const std::uint32_t loB = ((static_cast<std::uint32_t>(binsB[i]) & 0xffu) << 8) |
                                  (static_cast<std::uint32_t>(tempB) & 0xffu);
        const OcmbReply repA = s05OcmbTransfer(bus, 0u, baseA | ((ids[i] & 0xffu) << 16), loA, poll, limits);
        if (repA.error != 0) return repA.error;
        if (poll && repA.status != 0u) return -EIO;

        const OcmbReply repB = s05OcmbTransfer(bus, 0u, baseB | ((ids[i] & 0xffu) << 16), loB, poll, limits);
        if (repB.error != 0) return repB.error;
        if (poll && repB.status != 0u) return -EIO;
    }
    return 0;
}

// ===========================================================================
// 5. VF Points, Target DieSense & Proposed VF Points Engine
// ===========================================================================

const char *s05OcmbStatusName(std::uint8_t status) {
    switch (status) {
    case 0x00u: return "SUCCESS";
    case 0x01u: return "OC_LOCKED";
    case 0x02u: return "INVALID_DOMAIN";
    case 0x03u: return "MAX_RATIO_EXCEEDED";
    case 0x04u: return "MAX_VOLTAGE_EXCEEDED";
    case 0x05u: return "OC_NOT_SUPPORTED";
    case 0x06u: return "ILLEGAL_VR_ADDRESS";
    case 0x07u: return "INVALID_ICCMAX";
    case 0x08u: return "OCVOLT_OVRD_DIS";
    case 0x09u: return "INVALID_AVX_LEVEL";
    case 0x0Au: return "RUNTIME_DDR_OC_DIS";
    case 0x0Bu: return "INVALID_MC_REG_ID";
    case 0x0Fu: return "SAGV_BUSY";
    case 0x10u: return "INVALID_PARAMETER/SAGV_PT_IN_USE";
    case 0x11u: return "VF_PT_INDEX_NOT_SUPPORT";
    case 0x12u: return "EXCEED_MAX_VOLTAGE";
    case 0x13u: return "BELOW_UVP";
    case 0x14u: return "BELOW_MIN_VOLTAGE";
    case 0x1Fu: return "UNRECOGNIZED_CMD";
    default:    return "UNKNOWN";
    }
}

OcGateStatus s05ReadOcGate(R8LowLevelBus &bus, std::uint32_t capid0B, S05ExecutionMode mode) {
    OcGateStatus st;
    std::string vendor;
    const int intelRc = r8RequireIntelCpu(bus, &vendor);
    if (intelRc != 0) {
        st.ocLock = true;
        st.ocEnable = false;
        st.ocOptIn = false;
        st.ok = false;
        st.capid0bValid = false;
        st.ocEnableSource = "none";
        st.warningText = vendor.empty()
                             ? "Non-Intel host (-ENODEV) "
                             : ("Non-Intel host (" + vendor + ") (-ENODEV) ");
        return st;
    }
    std::uint64_t raw194 = 0;
    const int rc194 = bus.msrRead(0u, kMsrFlexRatio, raw194);
    if (rc194 != 0) {
        st.ocLock = true;
        st.ocEnable = false;
        st.ocOptIn = false;
        st.ok = false;
        st.warningText = "OC Lock! OC Dis! OC OptIn Dis! ";
        return st;
    }

    st.ocLock = (((raw194 >> 20) & 1u) != 0u);
    st.ocBins = static_cast<std::uint8_t>((raw194 >> 17) & 7u);
    st.ocEnable = (((capid0B >> 29) & 1u) != 0u);
    st.ocEnableSource = "capid0b";
    st.capid0bValid = true;
    st.ocmbCapsRaw = 0u;

    std::uint64_t raw195 = 0;
    (void)bus.msrRead(0u, kMsrOcOptIn, raw195);
    if (mode == S05ExecutionMode::FaithfulElfReplay) {
        // ELF get_oc_ok (0x2578d6) reads MSR 0x195 then hardcodes optin = true.
        st.ocOptIn = true;
    } else {
        // Bit 3 indicates opt-in mechanism present; bit 4 indicates opt-in enabled.
        const bool optInSupported = (((raw195 >> 3) & 1u) != 0u);
        const bool optInEnabled = (((raw195 >> 4) & 1u) != 0u);
        st.ocOptIn = !optInSupported || optInEnabled;
    }

    st.ok = !st.ocLock && st.ocEnable &&
            (mode == S05ExecutionMode::SafeHardwareWrite ? st.ocOptIn : true);

    if (st.ocLock) st.warningText += "OC Lock! ";
    if (!st.ocEnable) st.warningText += "OC Dis! ";
    if (!st.ocOptIn) st.warningText += "OC OptIn Dis! ";
    return st;
}

OcGateStatus s05ReadOcGateAuto(R8LowLevelBus &bus,
                               bool hasExplicitCapid0B,
                               std::uint32_t explicitCapid0B,
                               S05ExecutionMode mode,
                               const OcmbLimits &limits,
                               std::uint32_t *capid0BUsedOut,
                               int *pciReadErrorOut) {
    if (capid0BUsedOut) *capid0BUsedOut = explicitCapid0B;
    if (pciReadErrorOut) *pciReadErrorOut = 0;

    std::string vendor;
    const int intelRc = r8RequireIntelCpu(bus, &vendor);
    if (intelRc != 0) {
        OcGateStatus st;
        st.ocLock = true;
        st.ocEnable = false;
        st.ocOptIn = false;
        st.ok = false;
        st.capid0bValid = false;
        st.ocEnableSource = "none";
        st.warningText = vendor.empty()
                             ? "Non-Intel host (-ENODEV) "
                             : ("Non-Intel host (" + vendor + ") (-ENODEV) ");
        return st;
    }

    S05HostInfo host;
    (void)s05DetectIntelHost(bus, host);

    if (mode == S05ExecutionMode::SafeHardwareWrite &&
        !hasExplicitCapid0B &&
        !host.hasClientHostBridgeCapid0b) {
        OcGateStatus st;
        st.capid0bValid = false;
        if (capid0BUsedOut) *capid0BUsedOut = 0u;

        std::uint64_t raw194 = 0u;
        const int rc194 = bus.msrRead(0u, kMsrFlexRatio, raw194);
        if (rc194 != 0) {
            st.ocLock = true;
            st.ocEnable = false;
            st.ocOptIn = false;
            st.ok = false;
            st.ocEnableSource = "none";
            st.warningText = "OC Lock! OC Dis! OC OptIn Dis! ";
            return st;
        }

        st.ocLock = (((raw194 >> 20) & 1u) != 0u);
        st.ocBins = static_cast<std::uint8_t>((raw194 >> 17) & 7u);

        // Server / HEDT (SPR-WS / EMR / GNR-SP): query OCMB 0x80000001 GET_OC_CAPABILITIES
        // (bit 8 = Ratio OC enabled), falling back to MSR 0x194 OC_BINS > 0 only if OCMB fails.
        const OcmbReply capRep = s05OcmbTransfer(bus, 0u, 0x80000001u, 0u, true, limits);
        if (capRep.error == 0 && capRep.status == 0u) {
            st.ocmbCapsRaw = capRep.dataLo;
            st.ocEnable = (((capRep.dataLo >> 8) & 1u) != 0u);
            st.ocEnableSource = "ocmb_0x01";
        } else {
            st.ocmbCapsRaw = 0u;
            st.ocEnable = (st.ocBins > 0u);
            st.ocEnableSource = "msr_194_bins";
        }

        std::uint64_t raw195 = 0u;
        (void)bus.msrRead(0u, kMsrOcOptIn, raw195);
        const bool optInSupported = (((raw195 >> 3) & 1u) != 0u);
        const bool optInEnabled = (((raw195 >> 4) & 1u) != 0u);
        st.ocOptIn = !optInSupported || optInEnabled;

        st.ok = !st.ocLock && st.ocEnable && st.ocOptIn;
        if (st.ocLock) st.warningText += "OC Lock! ";
        if (!st.ocEnable) st.warningText += "OC Dis! ";
        if (!st.ocOptIn) st.warningText += "OC OptIn Dis! ";
        return st;
    }

    std::uint32_t capid0B = explicitCapid0B;
    if (!hasExplicitCapid0B) {
        const int prc = bus.pciRead(0u, 0u, 0u, 0xe8u, 4, capid0B);
        if (pciReadErrorOut) *pciReadErrorOut = prc;
        if (prc != 0) {
            OcGateStatus st;
            st.ocLock = true;
            st.ocEnable = false;
            st.ocOptIn = false;
            st.ok = false;
            st.capid0bValid = false;
            st.ocEnableSource = "capid0b";
            st.warningText = "OC Lock! OC Dis! OC OptIn Dis! ";
            return st;
        }
    }
    if (capid0BUsedOut) *capid0BUsedOut = capid0B;

    OcGateStatus st = s05ReadOcGate(bus, capid0B, mode);
    st.capid0bValid = hasExplicitCapid0B || host.hasClientHostBridgeCapid0b;
    return st;
}

int s05ReadVfPoints(R8LowLevelBus &bus, S05IntelGen gen, int domain, int coreOrTile,
                    bool perCore, const std::vector<std::uint32_t> &nvlCoreIds,
                    std::vector<VfPointEntry> &out,
                    S05ExecutionMode mode, const OcmbLimits &limits,
                    VfPointsReadDiag *diag) {
    out.clear();
    if (diag) *diag = VfPointsReadDiag();
    if (domain < 0 || domain > 31) return -EINVAL;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;

    const VfCodecVariant codec = (mode == S05ExecutionMode::SafeHardwareWrite)
                                     ? VfCodecVariant::SafeExact
                                     : ((gen != S05IntelGen::NovaLake && !perCore && domain == 0)
                                            ? VfCodecVariant::ElfLegacyCoreTrunc
                                            : VfCodecVariant::ElfRoundingWithSub1);

    if (gen == S05IntelGen::NovaLake) {
        std::uint32_t cid = 0u;
        if (perCore) {
            if (coreOrTile < 0 || static_cast<std::size_t>(coreOrTile) >= nvlCoreIds.size()) {
                return -EINVAL;
            }
            const int ovRc = s05SetPerCoreOverride(bus, true, limits);
            if (ovRc != 0) return ovRc;
            cid = nvlCoreIds[static_cast<std::size_t>(coreOrTile)] & 0x1fffu;
        } else {
            if (coreOrTile < 0 || coreOrTile > 1) {
                return (mode == S05ExecutionMode::SafeHardwareWrite) ? -EINVAL : 0;
            }
            if (nvlCoreIds.empty()) return -EINVAL;
            const std::size_t idx = (static_cast<std::size_t>(coreOrTile) < nvlCoreIds.size())
                                        ? static_cast<std::size_t>(coreOrTile)
                                        : 0u;
            cid = nvlCoreIds[idx] & 0x1fffu;
        }

        const std::uint32_t domField = perCore ? 0u : (static_cast<std::uint32_t>(domain) & 0x1fu);
        for (int pt = 0; pt <= 15; ++pt) {
            const std::uint32_t cmdHi = 0x84000032u |
                                        ((static_cast<std::uint32_t>(pt) & 0xfu) << 27) |
                                        (cid << 13) | (domField << 8);
            const OcmbReply rep = s05OcmbTransfer(bus, 0u, cmdHi, 0u, true, limits);
            if (rep.error != 0) return rep.error;
            if (rep.status != 0u) {
                if (diag) {
                    diag->stopOcmbStatus = rep.status;
                    diag->stopPointIndex = pt;
                    diag->vfCurveSupported = !out.empty();
                }
                break;
            }
            VfPointEntry e;
            e.pointIndex = pt;
            e.ratio = static_cast<int>(rep.dataLo & 0xffu);
            e.offsetMv = s05DecodeVfOffsetMv(rep.dataLo, codec);
            e.rawLo32 = rep.dataLo;
            out.push_back(e);
        }
        return 0;
    }

    // LegacyCml / AdlRplRkl / ArrowLake / SprHedt (1-based pt = 1..15)
    unsigned cpu = 0u;
    if (perCore) {
        if (coreOrTile < 0) return -EINVAL;
        const int ovRc = s05SetPerCoreOverride(bus, true, limits);
        if (ovRc != 0) return ovRc;
        cpu = static_cast<unsigned>(coreOrTile);
    }

    for (int pt = 1; pt <= 15; ++pt) {
        const std::uint32_t cmdHi = 0x80000010u |
                                    ((static_cast<std::uint32_t>(pt) & 0xffu) << 16) |
                                    ((static_cast<std::uint32_t>(domain) & 0xffu) << 8);
        const OcmbReply rep = s05OcmbTransfer(bus, cpu, cmdHi, 0u, true, limits);
        if (rep.error != 0) return rep.error;
        if (rep.status != 0u) {
            if (diag) {
                diag->stopOcmbStatus = rep.status;
                diag->stopPointIndex = pt;
                diag->vfCurveSupported = !out.empty();
                if (out.empty() && (rep.status == 0x05u || rep.status == 0x1fu)) {
                    const std::uint32_t domCmd = 0x80000010u |
                                                 ((static_cast<std::uint32_t>(domain) & 0xffu) << 8);
                    const OcmbReply domRep = s05OcmbTransfer(bus, cpu, domCmd, 0u, true, limits);
                    if (domRep.error == 0 && domRep.status == 0u) {
                        diag->hasDomainTargetFallback = true;
                        diag->domainTargetRawLo32 = domRep.dataLo;
                        diag->domainTargetRatio = static_cast<int>(domRep.dataLo & 0xffu);
                        diag->domainTargetOverrideMode = (((domRep.dataLo >> 20) & 1u) != 0u);
                        const std::uint32_t vid12 = (domRep.dataLo >> 8) & 0xfffu;
                        diag->domainTargetVoltMv = static_cast<int>(
                            std::llround(static_cast<double>(vid12) * 0.9766129));
                    }
                }
            }
            break;
        }
        VfPointEntry e;
        e.pointIndex = pt;
        e.ratio = static_cast<int>(rep.dataLo & 0xffu);
        e.offsetMv = s05DecodeVfOffsetMv(rep.dataLo, codec);
        e.rawLo32 = rep.dataLo;
        out.push_back(e);
    }
    return 0;
}

int s05WriteVfPointOffset(R8LowLevelBus &bus, S05IntelGen gen, int domain, int coreOrTile,
                          bool perCore, int uiRowIndex, int offsetMv,
                          const std::vector<std::uint32_t> &nvlCoreIds,
                          S05ExecutionMode mode, const OcmbLimits &limits) {
    if (domain < 0 || domain > 31 || uiRowIndex < 0) return -EINVAL;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;

    if (gen == S05IntelGen::NovaLake) {
        if (uiRowIndex > 15) return -EINVAL;

        const bool isRingTile = (!perCore && domain == 2);
        std::uint32_t cid = 0u;
        if (perCore) {
            if (coreOrTile < 0 || static_cast<std::size_t>(coreOrTile) >= nvlCoreIds.size()) {
                return -EINVAL;
            }
            cid = nvlCoreIds[static_cast<std::size_t>(coreOrTile)] & 0x1fffu;
        } else {
            if (coreOrTile < -1 || coreOrTile > 1) return -EINVAL;
            if (nvlCoreIds.empty()) return -EINVAL;
            const std::size_t idx = (coreOrTile >= 0 && static_cast<std::size_t>(coreOrTile) < nvlCoreIds.size())
                                        ? static_cast<std::size_t>(coreOrTile)
                                        : 0u;
            cid = nvlCoreIds[idx] & 0x1fffu;
        }

        // Hazard #15 (vfpoints_ring_nvl_1based_off_by_one):
        // Safe uses 0-based uiRowIndex (0..15); Faithful passes (uiRowIndex + 1) & 0xf (wraps row 15 -> pt 0!).
        const int pt = (isRingTile && mode == S05ExecutionMode::FaithfulElfReplay)
                           ? ((uiRowIndex + 1) & 0xf)
                           : uiRowIndex;

        // Hazard #16 (wr_vfpt_ring_nvl_drops_domain2): when legacy ring path (coreOrTile == -1) runs in Faithful.
        const bool dropDom2 = (isRingTile && coreOrTile < 0 && mode == S05ExecutionMode::FaithfulElfReplay);
        const std::uint32_t domField = perCore ? 0u : (dropDom2 ? 0u : (static_cast<std::uint32_t>(domain) & 0x1fu));

        const VfCodecVariant codec = (mode == S05ExecutionMode::SafeHardwareWrite)
                                         ? VfCodecVariant::SafeExact
                                         : (isRingTile ? VfCodecVariant::ElfRoundingWithSub1
                                                       : VfCodecVariant::ElfRoundingWithCallerP1);
        std::uint32_t encodedLo32 = 0u;
        const int encRc = s05EncodeVfOffsetLo32(offsetMv, codec, encodedLo32);
        if (encRc != 0) return encRc;

        const int ovRc = s05SetPerCoreOverride(bus, true, limits);
        if (ovRc != 0) return ovRc;

        const std::uint32_t cmdHi = 0x84000033u |
                                    ((static_cast<std::uint32_t>(pt) & 0xfu) << 27) |
                                    (cid << 13) | (domField << 8);
        const OcmbReply rep = s05OcmbTransfer(bus, 0u, cmdHi, encodedLo32, true, limits);
        if (rep.error != 0) return rep.error;
        if (mode == S05ExecutionMode::SafeHardwareWrite && rep.status != 0u) return -EIO;
        return 0;
    }

    // LegacyCml / AdlRplRkl / ArrowLake (uiRowIndex 0..14 -> 1-based pt 1..15)
    if (uiRowIndex > 14) return -EINVAL;
    const int pt = uiRowIndex + 1;

    VfCodecVariant codec = VfCodecVariant::SafeExact;
    if (mode == S05ExecutionMode::FaithfulElfReplay) {
        if (!perCore && domain == 0 && gen != S05IntelGen::ArrowLake) {
            codec = VfCodecVariant::ElfLegacyCoreTrunc;
        } else if (!perCore && domain == 2) {
            codec = VfCodecVariant::ElfRoundingWithSub1;
        } else {
            codec = VfCodecVariant::ElfRoundingWithCallerP1;
        }
    }

    std::uint32_t encodedLo32 = 0u;
    const int encRc = s05EncodeVfOffsetLo32(offsetMv, codec, encodedLo32);
    if (encRc != 0) return encRc;

    unsigned cpu = 0u;
    if (perCore) {
        if (coreOrTile < 0) return -EINVAL;
        const int ovRc = s05SetPerCoreOverride(bus, true, limits);
        if (ovRc != 0) return ovRc;
        cpu = static_cast<unsigned>(coreOrTile);
    } else if (domain == 0) {
        const int ovRc = s05SetPerCoreOverride(bus, false, limits);
        if (ovRc != 0) return ovRc;
    }

    const std::uint32_t cmdRead = 0x80000010u |
                                  ((static_cast<std::uint32_t>(pt) & 0xffu) << 16) |
                                  ((static_cast<std::uint32_t>(domain) & 0xffu) << 8);
    const OcmbReply rd = s05OcmbTransfer(bus, cpu, cmdRead, 0u, true, limits);
    if (rd.error != 0) return rd.error;
    if (mode == S05ExecutionMode::SafeHardwareWrite && rd.status != 0u) return -EIO;

    const std::uint32_t dataLo = (mode == S05ExecutionMode::SafeHardwareWrite)
                                     ? ((rd.dataLo & 0x001fffffu) | encodedLo32)
                                     : encodedLo32;
    const std::uint32_t cmdWrite = 0x80000011u |
                                   ((static_cast<std::uint32_t>(pt) & 0xffu) << 16) |
                                   ((static_cast<std::uint32_t>(domain) & 0xffu) << 8);
    const OcmbReply wr = s05OcmbTransfer(bus, cpu, cmdWrite, dataLo, true, limits);
    if (wr.error != 0) return wr.error;
    if (mode == S05ExecutionMode::SafeHardwareWrite && wr.status != 0u) return -EIO;
    return 0;
}

int s05WriteVfPointOffsetRingLegacy(R8LowLevelBus &bus, S05IntelGen gen,
                                    int uiRowIndex, int offsetMv,
                                    std::uint32_t nvlCid0,
                                    S05ExecutionMode mode, const OcmbLimits &limits) {
    if (uiRowIndex < 0) return -EINVAL;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;
    if (gen == S05IntelGen::NovaLake) {
        if (uiRowIndex > 15) return -EINVAL;
        const int pt = (mode == S05ExecutionMode::SafeHardwareWrite) ? uiRowIndex : ((uiRowIndex + 1) & 0xf);
        // Hazard #16 (wr_vfpt_ring_nvl_drops_domain2): ELF omits 0x200 on NVL!
        const std::uint32_t domField = (mode == S05ExecutionMode::SafeHardwareWrite) ? 2u : 0u;
        const VfCodecVariant codec = (mode == S05ExecutionMode::SafeHardwareWrite)
                                         ? VfCodecVariant::SafeExact
                                         : VfCodecVariant::ElfRoundingWithSub1;
        std::uint32_t encodedLo32 = 0u;
        const int encRc = s05EncodeVfOffsetLo32(offsetMv, codec, encodedLo32);
        if (encRc != 0) return encRc;

        const std::uint32_t baseField = ((static_cast<std::uint32_t>(pt) & 0xfu) << 27) |
                                        ((nvlCid0 & 0x1fffu) << 13) | (domField << 8);
        const OcmbReply rd = s05OcmbTransfer(bus, 0u, 0x84000032u | baseField, 0u, true, limits);
        if (rd.error != 0) return rd.error;
        if (mode == S05ExecutionMode::SafeHardwareWrite && rd.status != 0u) return -EIO;

        const std::uint32_t dataLo = (mode == S05ExecutionMode::SafeHardwareWrite)
                                         ? ((rd.dataLo & 0x001fffffu) | encodedLo32)
                                         : encodedLo32;
        const OcmbReply wr = s05OcmbTransfer(bus, 0u, 0x84000033u | baseField, dataLo, true, limits);
        if (wr.error != 0) return wr.error;
        if (mode == S05ExecutionMode::SafeHardwareWrite && wr.status != 0u) return -EIO;
        return 0;
    }

    return s05WriteVfPointOffset(bus, gen, 2, 0, false, uiRowIndex, offsetMv, {}, mode, limits);
}

int s05ReadVfUpdateTelemetry(R8LowLevelBus &bus, S05IntelGen gen, unsigned cpu,
                             bool nvlAdcEnabled, int nvlAdcMv,
                             double &freqMhzOut, int &voltMvOut, bool &usedMsr196Out) {
    freqMhzOut = 0.0;
    voltMvOut = 0;
    usedMsr196Out = false;
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;

    if (gen == S05IntelGen::ArrowLake || gen == S05IntelGen::NovaLake) {
        const int rc = s05ReadCorePllRatioVoltage(bus, cpu, freqMhzOut, voltMvOut);
        if (rc != 0) return rc;
        if (gen == S05IntelGen::NovaLake && nvlAdcEnabled) {
            voltMvOut = nvlAdcMv;
            usedMsr196Out = false;
        } else {
            usedMsr196Out = true;
        }
        return 0;
    }

    std::uint64_t raw198 = 0;
    const int rc = bus.msrRead(cpu, kMsrPerfStatus, raw198);
    if (rc != 0) return rc;
    freqMhzOut = static_cast<double>(decodeMsr198Ratio(raw198)) * 100.0;
    voltMvOut = decodeMsr198VoltMv(raw198);
    usedMsr196Out = false;
    return 0;
}

bool s05LookupLlcLoadlineMohm(int llcLevel, double &mohmOut) {
    // Exact target_diesense rd_ll() jump table (0x1688990 / 0x16889b4)
    switch (llcLevel) {
    case 1: mohmOut = 1.7; return true;
    case 2: mohmOut = 1.46; return true;
    case 3: mohmOut = 1.1; return true;
    case 4: mohmOut = 0.98; return true;
    case 5: mohmOut = 0.73; return true;
    case 6: mohmOut = 0.49; return true;
    case 7: mohmOut = 0.24; return true;
    case 8: mohmOut = 0.01; return true;
    default: return false;
    }
}

double s05ComputeDieSenseLoadCurrentA(const std::vector<double> &features,
                                      const std::vector<double> &weights) {
    // Exact target_diesense::C2 (0x9dbdcd..0x9dbe14) 7-weight .rodata vector
    // (0x1688a10..0x1688a3f + 0xbfc3333333333333 = -0.15)
    static const double kDefaultWeights[7] = {
        -240.890772, 0.045332, -0.00433, 11.791503, 6.155881, 31.694335, -0.15
    };
    const double *wPtr = weights.empty() ? kDefaultWeights : weights.data();
    const std::size_t wCount = weights.empty() ? 7u : weights.size();

    // Exact target_diesense::get_load_current (0x9db1c0..0x9db24e)
    double sum = wPtr[0];
    for (std::size_t i = 0u; i + 1u < wCount && i < features.size(); ++i) {
        sum += features[i] * wPtr[i + 1u];
    }
    double currentA = (sum * 187.0) / 210.0;
    if (!std::isfinite(currentA)) {
        return currentA;
    }
    if (currentA < 35.0) {
        currentA = 25.0;
    }
    return currentA;
}

double s05ComputeDieSenseCoolerScore(const std::vector<double> &features,
                                     double powerW) {
    // Exact target_diesense::C2 (0x9dbe41..0x9dc2d5) 8x12 .rodata cooler table (0x1688a40..0x1688c6f)
    static const double kLowerBounds[12] = {
        390.0, 330.0, 270.0, 240.0, 210.0, 180.0, 150.0, 120.0, 90.0, 60.0, 30.0, 0.0
    };
    static const double kIntercept[12] = {
        194.5313446, 194.5313446, 194.5313446, 194.5313446,
        216.5516083, 211.7115051, 218.0010559, 218.1623749,
        216.2881287, 210.6356689, 202.0281311, 193.1213226
    };
    static const double kWeights[5][12] = {
        {-4.200904846, -4.200904846, -4.200904846, -4.200904846,
         -3.905636072, -4.28105545,  -4.415325165, -4.337329388,
         -4.289204121, -4.110427856, -3.864483118, -3.695899248},
        {-1.1, -1.1, -1.1, -1.1, -1.1, -1.1, -1.1, -1.2, -1.4, -1.6, -1.8, -2.0},
        {-1.155860543, -1.155860543, -1.155860543, -1.155860543,
         -1.08873105,  -1.116805553, -1.155038357, -1.183441997,
         -1.220295668, -1.236310005, -1.22932148,  -1.217353821},
        {0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0},
        {0.407579154, 0.407579154, 0.407579154, 0.407579154,
         0.307599872, 0.379118413, 0.373381436, 0.412768364,
         0.455826342, 0.539043069, 0.623564363, 0.689114153}
    };

    // Exact target_diesense::get_cooler (0x9db280..0x9db3bd)
    std::size_t col = 0u;
    bool matched = false;
    for (std::size_t c = 0u; c < 12u; ++c) {
        if (powerW >= kLowerBounds[c]) {
            col = c;
            matched = true;
            break;
        }
    }
    if (!matched) {
        col = 0u;
    }

    double score = kIntercept[col];
    for (std::size_t k = 0u; k < 5u && k < features.size(); ++k) {
        score += features[k] * kWeights[k][col];
    }
    return score + 5.0;
}

static double interpolateFusedVfMv(double freqMhz,
                                   const std::vector<std::pair<double, double>> &curve) {
    // Matches target_diesense::C2 piecewise-linear interpolation (0x9dcb22..0x9dcb46).
    static const std::pair<double, double> kDefaultAnchors[7] = {
        {800.0, 680.0}, {3000.0, 880.0}, {4000.0, 1020.0}, {4500.0, 1100.0},
        {5000.0, 1190.0}, {5500.0, 1295.0}, {6000.0, 1410.0}
    };
    const std::pair<double, double> *pts = curve.empty() ? kDefaultAnchors : curve.data();
    const std::size_t n = curve.empty() ? 7u : curve.size();
    if (n == 1u) {
        return std::max(600.0, std::min(1600.0, pts[0].second));
    }
    if (freqMhz <= pts[0].first) {
        return std::max(600.0, std::min(1600.0, pts[0].second));
    }
    if (freqMhz >= pts[n - 1u].first) {
        const double x0 = pts[n - 2u].first;
        const double y0 = pts[n - 2u].second;
        const double x1 = pts[n - 1u].first;
        const double y1 = pts[n - 1u].second;
        const double span = x1 - x0;
        const double v = (span == 0.0) ? y1 : (y0 + ((freqMhz - x0) / span) * (y1 - y0));
        return std::max(600.0, std::min(1600.0, v));
    }
    std::size_t lo = 0u;
    for (std::size_t i = 0u; i + 1u < n; ++i) {
        if (freqMhz >= pts[i].first) {
            lo = i;
        } else {
            break;
        }
    }
    const double x0 = pts[lo].first;
    const double y0 = pts[lo].second;
    const double x1 = pts[lo + 1u].first;
    const double y1 = pts[lo + 1u].second;
    const double span = x1 - x0;
    const double v = (span == 0.0) ? y0 : (y0 + ((freqMhz - x0) / span) * (y1 - y0));
    return std::max(600.0, std::min(1600.0, v));
}

static double resolveActivePcoresForRatio(int ratio, const DieSenseModelParams &cfg) {
    if (cfg.trlRatios.empty()) {
        return cfg.numPcores;
    }
    // Exact target_diesense::on_pushButton_clicked (0xade100 lines 191-202, 1371-1384):
    // scan TRL downward to find highest active-core bucket k+1 with ratio <= trl[k].
    for (std::size_t idx = cfg.trlRatios.size(); idx > 0u; --idx) {
        const std::size_t k = idx - 1u;
        if (ratio <= cfg.trlRatios[k]) {
            double active = static_cast<double>(k + 1u);
            if (cfg.numPcores > 0.0 && active > cfg.numPcores) {
                active = cfg.numPcores;
            }
            return active;
        }
    }
    return 1.0;
}

int s05ComputeDieSenseProposal(const std::vector<VfPointEntry> &currentPoints,
                               int llcLevel, double acLlMohm, double dcLlMohm,
                               int selectedRow, int targetDieSenseMv,
                               std::vector<DieSenseProposalRow> &out,
                               const DieSenseModelParams *model) {
    out.clear();
    double vrmLlMohm = 0.0;
    if (currentPoints.empty() || !s05LookupLlcLoadlineMohm(llcLevel, vrmLlMohm)) return -EINVAL;
    if (selectedRow < 0 || static_cast<std::size_t>(selectedRow) >= currentPoints.size()) return -EINVAL;
    if (!std::isfinite(acLlMohm) || !std::isfinite(dcLlMohm) ||
        acLlMohm < 0.0 || acLlMohm > 100.0 || dcLlMohm < 0.0 || dcLlMohm > 100.0) return -EINVAL;
    if (targetDieSenseMv < 400 || targetDieSenseMv > 2000) return -EINVAL;

    const DieSenseModelParams cfg = model ? *model : DieSenseModelParams();
    if (!std::isfinite(cfg.numPcores) || !std::isfinite(cfg.numEcores) ||
        !std::isfinite(cfg.htEnabled) || !std::isfinite(cfg.ecoreFreqMhz) ||
        !std::isfinite(cfg.coolerScore) || !std::isfinite(cfg.coolerPowerW) ||
        !std::isfinite(cfg.coolerTempC) || !std::isfinite(cfg.coolerAuxFeat3) ||
        !std::isfinite(cfg.targetFreqMhz) || cfg.targetFreqMhz < 0.0 || cfg.targetFreqMhz > 20000.0) {
        return -EINVAL;
    }
    for (std::size_t wi = 0u; wi < cfg.loadCurrentWeights.size(); ++wi) {
        if (!std::isfinite(cfg.loadCurrentWeights[wi])) return -EINVAL;
    }
    for (std::size_t ci = 0u; ci < cfg.fusedVfCurve.size(); ++ci) {
        if (!std::isfinite(cfg.fusedVfCurve[ci].first) ||
            !std::isfinite(cfg.fusedVfCurve[ci].second)) {
            return -EINVAL;
        }
    }
    for (std::size_t ti = 0u; ti < cfg.trlRatios.size(); ++ti) {
        if (cfg.trlRatios[ti] < 0 || cfg.trlRatios[ti] > 255) return -EINVAL;
    }

    double effectiveCooler = cfg.coolerScore;
    if (cfg.computeCoolerFromTable) {
        // ELF target_diesense cooler feature vector (0x9defe0..0x9df0d2):
        // { numPcores + 0.25 * numEcores, htEnabled, tempC, auxFeat3, powerW }
        std::vector<double> coolerFeats(5u, 0.0);
        coolerFeats[0] = cfg.numPcores + 0.25 * cfg.numEcores;
        coolerFeats[1] = cfg.htEnabled;
        coolerFeats[2] = cfg.coolerTempC;
        coolerFeats[3] = cfg.coolerAuxFeat3;
        coolerFeats[4] = cfg.coolerPowerW;
        effectiveCooler = s05ComputeDieSenseCoolerScore(coolerFeats, cfg.coolerPowerW);
        if (!std::isfinite(effectiveCooler)) return -ERANGE;
    }

    const double effectiveEcoreFreq = (cfg.numEcores > 0.0) ? cfg.ecoreFreqMhz : 0.0;
    const std::size_t n = currentPoints.size();

    std::vector<double> freqMhzVec(n, 0.0);
    std::vector<double> loadCurrentVec(n, 0.0);
    std::vector<double> netLlDeltaVec(n, 0.0);
    std::vector<double> baseVidVec(n, 0.0);
    std::vector<double> effVidVec(n, 0.0);
    std::vector<int> proposedOffsetVec(n, 0);

    for (std::size_t i = 0u; i < n; ++i) {
        const VfPointEntry &pt = currentPoints[i];
        if (pt.ratio < 0 || pt.ratio > 255) return -EINVAL;
        const double freqMhz = static_cast<double>(pt.ratio) * 100.0;
        const double activePcores = resolveActivePcoresForRatio(pt.ratio, cfg);

        // ELF target_diesense::get_load_current feature vector (0x9dd19a..0x9dd262):
        // { pcoreFreqMhz, ecoreFreqMhz, activePcores, numEcores, htEnabled, coolerScore }
        std::vector<double> loadFeats(6u, 0.0);
        loadFeats[0] = freqMhz;
        loadFeats[1] = effectiveEcoreFreq;
        loadFeats[2] = activePcores;
        loadFeats[3] = cfg.numEcores;
        loadFeats[4] = cfg.htEnabled;
        loadFeats[5] = effectiveCooler;

        const double loadCurrentA = s05ComputeDieSenseLoadCurrentA(loadFeats, cfg.loadCurrentWeights);
        const double netLlDeltaMv = loadCurrentA * (acLlMohm - vrmLlMohm);
        if (!std::isfinite(loadCurrentA) || loadCurrentA < 0.0 || !std::isfinite(netLlDeltaMv)) {
            return -ERANGE;
        }

        double baseVidMv = 0.0;
        if (i < cfg.baseVidsMv.size() && std::isfinite(cfg.baseVidsMv[i])) {
            baseVidMv = std::max(600.0, std::min(1600.0, cfg.baseVidsMv[i]));
        } else {
            baseVidMv = interpolateFusedVfMv(freqMhz, cfg.fusedVfCurve);
        }

        const int clampedOff = clampInt(pt.offsetMv, -1000, 999);
        freqMhzVec[i] = freqMhz;
        loadCurrentVec[i] = loadCurrentA;
        netLlDeltaVec[i] = netLlDeltaMv;
        baseVidVec[i] = baseVidMv;
        proposedOffsetVec[i] = clampedOff;
        effVidVec[i] = baseVidMv + static_cast<double>(clampedOff);
    }

    auto clampDownFrom = [&](std::size_t startIdx) {
        if (!cfg.enforceMonotonicity || startIdx == 0u) return;
        double ceilingVid = effVidVec[startIdx];
        for (std::size_t idx = startIdx; idx > 0u; --idx) {
            const std::size_t j = idx - 1u;
            if (effVidVec[j] > ceilingVid) {
                proposedOffsetVec[j] = roundDoubleToIntClamped(ceilingVid - baseVidVec[j], -1000, 999);
                effVidVec[j] = baseVidVec[j] + static_cast<double>(proposedOffsetVec[j]);
            }
            ceilingVid = effVidVec[j];
        }
    };

    auto clampUpFrom = [&](std::size_t startIdx) {
        if (!cfg.enforceMonotonicity) return;
        double floorVid = effVidVec[startIdx];
        for (std::size_t j = startIdx + 1u; j < n; ++j) {
            if (effVidVec[j] < floorVid) {
                proposedOffsetVec[j] = roundDoubleToIntClamped(floorVid - baseVidVec[j], -1000, 999);
                effVidVec[j] = baseVidVec[j] + static_cast<double>(proposedOffsetVec[j]);
            }
            floorVid = effVidVec[j];
        }
    };

    bool usedExactAnchor = false;
    std::size_t exactAnchorRow = static_cast<std::size_t>(selectedRow);

    if (cfg.targetFreqMhz > 0.0) {
        // Check for exact VF-point frequency match first
        bool matchedExact = false;
        for (std::size_t i = 0u; i < n; ++i) {
            if (std::fabs(cfg.targetFreqMhz - freqMhzVec[i]) < 1e-6) {
                exactAnchorRow = i;
                matchedExact = true;
                break;
            }
        }

        if (matchedExact || n == 1u || cfg.targetFreqMhz <= freqMhzVec[0] ||
            cfg.targetFreqMhz >= freqMhzVec[n - 1u]) {
            if (!matchedExact) {
                exactAnchorRow = (cfg.targetFreqMhz <= freqMhzVec[0]) ? 0u : (n - 1u);
            }
            usedExactAnchor = true;
            proposedOffsetVec[exactAnchorRow] = roundDoubleToIntClamped(
                static_cast<double>(targetDieSenseMv) - baseVidVec[exactAnchorRow] - netLlDeltaVec[exactAnchorRow],
                -1000, 999);
            effVidVec[exactAnchorRow] =
                baseVidVec[exactAnchorRow] + static_cast<double>(proposedOffsetVec[exactAnchorRow]);
            clampDownFrom(exactAnchorRow);
            clampUpFrom(exactAnchorRow);
        } else {
            // Strictly between VF point lo and hi = lo + 1 (pseudo-0x9de100.json:440-894)
            std::size_t lo = 0u;
            for (std::size_t i = 0u; i + 1u < n; ++i) {
                if (freqMhzVec[i] < cfg.targetFreqMhz && cfg.targetFreqMhz < freqMhzVec[i + 1u]) {
                    lo = i;
                    break;
                }
            }
            const std::size_t hi = lo + 1u;
            const int targetRatioApprox = clampDoubleToInt(static_cast<double>(std::llround(cfg.targetFreqMhz / 100.0)), 0, 255);
            const double activePcoresT = resolveActivePcoresForRatio(targetRatioApprox, cfg);
            std::vector<double> loadFeatsT(6u, 0.0);
            loadFeatsT[0] = cfg.targetFreqMhz;
            loadFeatsT[1] = effectiveEcoreFreq;
            loadFeatsT[2] = activePcoresT;
            loadFeatsT[3] = cfg.numEcores;
            loadFeatsT[4] = cfg.htEnabled;
            loadFeatsT[5] = effectiveCooler;

            const double loadCurrentT = s05ComputeDieSenseLoadCurrentA(loadFeatsT, cfg.loadCurrentWeights);
            const double netLlDeltaT = loadCurrentT * (acLlMohm - vrmLlMohm);
            if (!std::isfinite(loadCurrentT) || loadCurrentT < 0.0 || !std::isfinite(netLlDeltaT)) {
                return -ERANGE;
            }

            const double vt = static_cast<double>(targetDieSenseMv) - netLlDeltaT;
            const double f0 = freqMhzVec[lo];
            const double f1 = freqMhzVec[hi];
            const double span = f1 - f0;
            const double v0 = effVidVec[lo];
            const double v1 = effVidVec[hi];

            if (vt <= v0) {
                if (std::fabs(vt - v0) < 1e-9) {
                    proposedOffsetVec[hi] = roundDoubleToIntClamped(vt - baseVidVec[hi], -1000, 999);
                    effVidVec[hi] = baseVidVec[hi] + static_cast<double>(proposedOffsetVec[hi]);
                    clampUpFrom(hi);
                } else if (vt < v1) {
                    const double denom = f1 - cfg.targetFreqMhz;
                    const double v0New = (denom != 0.0) ? (v1 - (span / denom) * (v1 - vt)) : vt;
                    proposedOffsetVec[lo] = roundDoubleToIntClamped(v0New - baseVidVec[lo], -1000, 999);
                    effVidVec[lo] = baseVidVec[lo] + static_cast<double>(proposedOffsetVec[lo]);
                    clampDownFrom(lo);
                } else {
                    proposedOffsetVec[lo] = roundDoubleToIntClamped(vt - baseVidVec[lo], -1000, 999);
                    effVidVec[lo] = baseVidVec[lo] + static_cast<double>(proposedOffsetVec[lo]);
                    clampDownFrom(lo);
                    if (vt > v1) {
                        proposedOffsetVec[hi] = roundDoubleToIntClamped(vt - baseVidVec[hi], -1000, 999);
                        effVidVec[hi] = baseVidVec[hi] + static_cast<double>(proposedOffsetVec[hi]);
                        clampUpFrom(hi);
                    }
                }
            } else {
                const double denom = cfg.targetFreqMhz - f0;
                const double v1New = (denom != 0.0) ? (v0 + (span / denom) * (vt - v0)) : vt;
                proposedOffsetVec[hi] = roundDoubleToIntClamped(v1New - baseVidVec[hi], -1000, 999);
                effVidVec[hi] = baseVidVec[hi] + static_cast<double>(proposedOffsetVec[hi]);
                clampUpFrom(hi);
            }
        }
    } else {
        usedExactAnchor = true;
        proposedOffsetVec[exactAnchorRow] = roundDoubleToIntClamped(
            static_cast<double>(targetDieSenseMv) - baseVidVec[exactAnchorRow] - netLlDeltaVec[exactAnchorRow],
            -1000, 999);
        effVidVec[exactAnchorRow] =
            baseVidVec[exactAnchorRow] + static_cast<double>(proposedOffsetVec[exactAnchorRow]);
        clampDownFrom(exactAnchorRow);
        clampUpFrom(exactAnchorRow);
    }

    out.reserve(n);
    for (std::size_t i = 0u; i < n; ++i) {
        DieSenseProposalRow row;
        row.pointIndex = currentPoints[i].pointIndex;
        row.ratio = currentPoints[i].ratio;
        row.loadCurrentA = loadCurrentVec[i];
        row.proposedOffsetMv = proposedOffsetVec[i];
        if (usedExactAnchor && i == exactAnchorRow) {
            row.targetDieSenseMv = targetDieSenseMv;
        } else {
            row.targetDieSenseMv = roundDoubleToIntClamped(
                baseVidVec[i] + static_cast<double>(proposedOffsetVec[i]) + netLlDeltaVec[i], 0, 5000);
        }
        out.push_back(row);
    }
    return 0;
}

std::string s05FormatProposedVfTable(const std::vector<DieSenseProposalRow> &rows) {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << "Point\tRatio\tProposed Offset (mV)\n";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        os << "VF Point " << rows[i].pointIndex
           << "\t" << rows[i].ratio << "x"
           << "\t" << rows[i].proposedOffsetMv << " mv\n";
    }
    return os.str();
}

// ===========================================================================
// 6. Intel VF Curve Sweep & Live Trace State Machine
// ===========================================================================

void s05SortVfCurveSamples(std::vector<VfCurveSample> &samples, S05ExecutionMode mode) {
    if (samples.size() <= 1u) return;

    if (mode == S05ExecutionMode::SafeHardwareWrite) {
        std::stable_sort(samples.begin(), samples.end(),
                         [](const VfCurveSample &a, const VfCurveSample &b) {
                             if (a.coreIndex != b.coreIndex) return a.coreIndex < b.coreIndex;
                             if (a.freqMhz != b.freqMhz) return a.freqMhz < b.freqMhz;
                             return a.voltMv < b.voltMv;
                         });
        return;
    }

    // Hazard #21a (vf_curve_sortit_breaks_fv_pairing):
    // Faithful intel_vf_curve::sortit (0x8e8870) runs two independent 50-pass bubble sorts
    // on freqMhz and voltMv separately, breaking (freq, volt) pairs!
    const std::size_t n = samples.size();
    for (int pass = 0; pass < 50; ++pass) {
        for (std::size_t i = 0; i + 1u < n; ++i) {
            if (samples[i].freqMhz > samples[i + 1u].freqMhz) {
                std::swap(samples[i].freqMhz, samples[i + 1u].freqMhz);
            }
        }
    }
    for (int pass = 0; pass < 50; ++pass) {
        for (std::size_t i = 0; i + 1u < n; ++i) {
            if (samples[i].voltMv > samples[i + 1u].voltMv) {
                std::swap(samples[i].voltMv, samples[i + 1u].voltMv);
            }
        }
    }
}

std::string s05AlignFreq(int freq) {
    // Exact alignit_freq<int> (0x8e90a0) padding: >999: 0, >99: 1, >=10: 2, <10: 3
    if (freq > 999) return std::to_string(freq);
    if (freq > 99) return " " + std::to_string(freq);
    if (freq >= 10) return "  " + std::to_string(freq);
    return "   " + std::to_string(freq);
}

VfCurveSweepResult s05RunVfCurveSweep(R8LowLevelBus &bus,
                                      const VfCurveSweepConfig &cfg,
                                      const std::atomic<bool> *cancelled) {
    VfCurveSweepResult res;
    if (cfg.sweepRatios.empty()) {
        res.error = -EINVAL;
        return res;
    }
    if (cfg.gen == S05IntelGen::NovaLake &&
        (cfg.computeUnit < 0 || cfg.computeUnit > 1 ||
         cfg.numComputeUnits < 1 || cfg.numComputeUnits > 2)) {
        res.error = -EINVAL;
        return res;
    }
    if (isCancelled(cancelled)) {
        res.error = -ECANCELED;
        return res;
    }
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) {
        res.error = intelRc;
        return res;
    }

    // 1. NVL OC Gate Check (Hazard #19)
    if (cfg.gen == S05IntelGen::NovaLake) {
        std::uint32_t capid0B = 0u;
        const int prc = bus.pciRead(0u, 0u, 0u, 0xe8u, 4, capid0B);
        if (prc != 0) {
            res.error = prc;
            return res;
        }
        const OcGateStatus gate = s05ReadOcGate(bus, capid0B, cfg.mode);
        if (cfg.mode == S05ExecutionMode::SafeHardwareWrite && !gate.ok) {
            res.error = -EACCES;
            return res;
        }
    }

    const double bclk = (std::isfinite(cfg.bclkMhz) && cfg.bclkMhz >= 20.0 && cfg.bclkMhz <= 700.0)
                            ? cfg.bclkMhz
                            : 100.0;
    const int primaryCu = (cfg.gen == S05IntelGen::NovaLake) ? cfg.computeUnit : 0;
    const int secondaryCu = 1 - primaryCu;
    const bool dualCu = (cfg.gen == S05IntelGen::NovaLake && cfg.numComputeUnits > 1);

    // 2. Save Original Turbo Ratio Limits, Uncore Ratio & Per-Core Caps + Install No-Throw RAII Guard
    std::uint64_t saved1AD = 0u;
    std::uint64_t saved650 = 0u;
    std::uint64_t saved620Cu0 = 0u;
    std::uint64_t saved620Cu1 = 0u;
    bool haveSaved1AD = false;
    bool haveSaved650 = false;
    bool haveSaved620Cu0 = false;
    bool haveSaved620Cu1 = false;
    bool ringDownbinDisabled = false;

    std::vector<int> savedNvlPcoreRatios;
    std::vector<int> savedNvlPcoreCounts;
    std::vector<int> savedNvlEcoreRatios;
    std::vector<int> savedNvlEcoreCounts;
    std::vector<int> savedNvlPcoreRatiosCu1;
    std::vector<int> savedNvlPcoreCountsCu1;
    std::vector<int> savedNvlEcoreRatiosCu1;
    std::vector<int> savedNvlEcoreCountsCu1;
    bool haveSavedNvl = false;
    bool haveSavedNvlCu1 = false;

    std::vector<std::uint32_t> savedPerCoreIds;
    std::vector<int> savedPerCoreRatios;

    if (cfg.gen == S05IntelGen::NovaLake) {
        const int rcP = s05GetNvlOcTurboRatioLimits(bus, false, primaryCu,
                                                    savedNvlPcoreRatios, savedNvlPcoreCounts, cfg.limits);
        if (rcP != 0) {
            res.error = rcP;
            return res;
        }
        const int rcE = s05GetNvlOcTurboRatioLimits(bus, true, primaryCu,
                                                    savedNvlEcoreRatios, savedNvlEcoreCounts, cfg.limits);
        if (rcE != 0) {
            res.error = rcE;
            return res;
        }
        haveSavedNvl = true;
        if (dualCu) {
            const int rcP1 = s05GetNvlOcTurboRatioLimits(bus, false, secondaryCu,
                                                         savedNvlPcoreRatiosCu1, savedNvlPcoreCountsCu1, cfg.limits);
            if (rcP1 != 0) {
                res.error = rcP1;
                return res;
            }
            const int rcE1 = s05GetNvlOcTurboRatioLimits(bus, true, secondaryCu,
                                                         savedNvlEcoreRatiosCu1, savedNvlEcoreCountsCu1, cfg.limits);
            if (rcE1 != 0) {
                res.error = rcE1;
                return res;
            }
            haveSavedNvlCu1 = true;
        }
    } else {
        const int rc1 = bus.msrRead(0u, kMsrTurboRatioLimit, saved1AD);
        if (rc1 != 0) {
            res.error = rc1;
            return res;
        }
        haveSaved1AD = true;
        if (cfg.includeAtom || !cfg.ecoreCpus.empty()) {
            const int rc2 = bus.msrRead(0u, kMsrAtomTurboRatioLimit, saved650);
            if (rc2 != 0) {
                res.error = rc2;
                return res;
            }
            haveSaved650 = true;
        }
    }

    if (!cfg.perCoreMode && cfg.includeRing) {
        const unsigned ringCpu0 = (cfg.gen == S05IntelGen::NovaLake) ? cfg.ringCpuCu0 : 0u;
        if (bus.msrRead(ringCpu0, kMsrUncoreRatioLimit, saved620Cu0) == 0) {
            haveSaved620Cu0 = true;
        }
        if (dualCu) {
            if (bus.msrRead(cfg.ringCpuCu1, kMsrUncoreRatioLimit, saved620Cu1) == 0) {
                haveSaved620Cu1 = true;
            }
        }
    }

    auto resolveCoreIdForIndex = [&](std::size_t idx, unsigned fallbackCpu) -> std::uint32_t {
        if (cfg.gen == S05IntelGen::NovaLake) {
            if (idx < cfg.nvlCoreIds.size()) return cfg.nvlCoreIds[idx] & 0x1fffu;
            return static_cast<std::uint32_t>(fallbackCpu) & 0x1fffu;
        }
        return static_cast<std::uint32_t>(fallbackCpu);
    };

    if (cfg.perCoreMode && !cfg.pcoreCpus.empty()) {
        savedPerCoreIds.reserve(cfg.pcoreCpus.size());
        savedPerCoreRatios.reserve(cfg.pcoreCpus.size());
        for (std::size_t pi = 0u; pi < cfg.pcoreCpus.size(); ++pi) {
            const std::uint32_t cidOrCpu = resolveCoreIdForIndex(pi, cfg.pcoreCpus[pi]);
            const OcmbReply rd = (cfg.gen == S05IntelGen::NovaLake)
                                     ? s05OcmbTransfer(bus, 0u, 0x8000001cu | (cidOrCpu << 13), 0u, true, cfg.limits)
                                     : s05OcmbTransfer(bus, cfg.pcoreCpus[pi], 0x8000001cu, 0u, true, cfg.limits);
            if (rd.error != 0) {
                res.error = rd.error;
                return res;
            }
            const int origRatio = static_cast<int>(rd.dataLo & 0xffu);
            if (origRatio > 0) {
                savedPerCoreIds.push_back(cidOrCpu);
                savedPerCoreRatios.push_back(origRatio);
            }
        }
    }

    struct TurboRestoreGuard {
        R8LowLevelBus &busRef;
        const VfCurveSweepConfig &cfgRef;
        VfCurveSweepResult &resRef;
        int primaryCuVal;
        int secondaryCuVal;
        bool &haveSaved1ADRef;
        std::uint64_t &saved1ADRef;
        bool &haveSaved650Ref;
        std::uint64_t &saved650Ref;
        bool &haveSaved620Cu0Ref;
        std::uint64_t &saved620Cu0Ref;
        bool &haveSaved620Cu1Ref;
        std::uint64_t &saved620Cu1Ref;
        bool &ringDownbinDisabledRef;
        bool &haveSavedNvlRef;
        bool &haveSavedNvlCu1Ref;
        std::vector<int> &nvlPcoreRatiosRef;
        std::vector<int> &nvlPcoreCountsRef;
        std::vector<int> &nvlEcoreRatiosRef;
        std::vector<int> &nvlEcoreCountsRef;
        std::vector<int> &nvlPcoreRatiosCu1Ref;
        std::vector<int> &nvlPcoreCountsCu1Ref;
        std::vector<int> &nvlEcoreRatiosCu1Ref;
        std::vector<int> &nvlEcoreCountsCu1Ref;
        std::vector<std::uint32_t> &savedPerCoreIdsRef;
        std::vector<int> &savedPerCoreRatiosRef;

        TurboRestoreGuard &operator=(const TurboRestoreGuard &) = delete;

        ~TurboRestoreGuard() {
            try {
                if (ringDownbinDisabledRef) {
                    (void)s05SetRingDownbinDisable(busRef, false, cfgRef.mode, cfgRef.limits);
                }
                if (haveSaved620Cu0Ref) {
                    const unsigned ringCpu0 = (cfgRef.gen == S05IntelGen::NovaLake) ? cfgRef.ringCpuCu0 : 0u;
                    (void)busRef.msrWrite(ringCpu0, kMsrUncoreRatioLimit, saved620Cu0Ref);
                }
                if (haveSaved620Cu1Ref) {
                    (void)busRef.msrWrite(cfgRef.ringCpuCu1, kMsrUncoreRatioLimit, saved620Cu1Ref);
                }
                if (!savedPerCoreRatiosRef.empty()) {
                    (void)s05WritePerCoreRatioLimits(busRef, cfgRef.gen, primaryCuVal,
                                                     savedPerCoreIdsRef, savedPerCoreRatiosRef,
                                                     cfgRef.mode, cfgRef.limits);
                }
                if (cfgRef.gen == S05IntelGen::NovaLake && haveSavedNvlRef) {
                    if (!cfgRef.perCoreMode && cfgRef.mode == S05ExecutionMode::FaithfulElfReplay) {
                        // Hazard #20 (vf_curve_get_vid_finish_nvl_triple_get_no_restore):
                        // Faithful get_vid_finish() calls Get_OcTurboRatioLimits 3x instead of Set!
                        std::vector<int> tmpR;
                        std::vector<int> tmpC;
                        (void)s05GetNvlOcTurboRatioLimits(busRef, false, primaryCuVal, tmpR, tmpC, cfgRef.limits);
                        ++resRef.nvlTurboGetCallsInFinish;
                        (void)s05GetNvlOcTurboRatioLimits(busRef, true, primaryCuVal, tmpR, tmpC, cfgRef.limits);
                        ++resRef.nvlTurboGetCallsInFinish;
                        (void)s05GetNvlOcTurboRatioLimits(busRef, false, primaryCuVal, tmpR, tmpC, cfgRef.limits);
                        ++resRef.nvlTurboGetCallsInFinish;
                        resRef.turboLimitsRestored = false;
                    } else {
                        const int rP = s05SetNvlOcTurboRatioLimits(
                            busRef, false, primaryCuVal, nvlPcoreRatiosRef, nvlPcoreCountsRef, cfgRef.limits);
                        if (rP == 0) ++resRef.nvlTurboSetCallsInFinish;
                        const int rE = s05SetNvlOcTurboRatioLimits(
                            busRef, true, primaryCuVal, nvlEcoreRatiosRef, nvlEcoreCountsRef, cfgRef.limits);
                        if (rE == 0) ++resRef.nvlTurboSetCallsInFinish;
                        bool ok = (rP == 0 && rE == 0);
                        if (haveSavedNvlCu1Ref) {
                            const int rP1 = s05SetNvlOcTurboRatioLimits(
                                busRef, false, secondaryCuVal, nvlPcoreRatiosCu1Ref, nvlPcoreCountsCu1Ref, cfgRef.limits);
                            if (rP1 == 0) ++resRef.nvlTurboSetCallsInFinish;
                            const int rE1 = s05SetNvlOcTurboRatioLimits(
                                busRef, true, secondaryCuVal, nvlEcoreRatiosCu1Ref, nvlEcoreCountsCu1Ref, cfgRef.limits);
                            if (rE1 == 0) ++resRef.nvlTurboSetCallsInFinish;
                            if (rP1 != 0 || rE1 != 0) ok = false;
                        }
                        resRef.turboLimitsRestored = ok;
                    }
                } else {
                    bool ok = true;
                    if (haveSaved1ADRef) {
                        if (busRef.msrWrite(0u, kMsrTurboRatioLimit, saved1ADRef) != 0) ok = false;
                    }
                    if (haveSaved650Ref) {
                        if (busRef.msrWrite(0u, kMsrAtomTurboRatioLimit, saved650Ref) != 0) ok = false;
                    }
                    resRef.turboLimitsRestored = ok && haveSaved1ADRef;
                }
            } catch (...) {
                // SA-08: never allow exceptions to escape RAII destructor
            }
        }
    } guard{bus, cfg, res, primaryCu, secondaryCu,
            haveSaved1AD, saved1AD, haveSaved650, saved650,
            haveSaved620Cu0, saved620Cu0, haveSaved620Cu1, saved620Cu1,
            ringDownbinDisabled, haveSavedNvl, haveSavedNvlCu1,
            savedNvlPcoreRatios, savedNvlPcoreCounts,
            savedNvlEcoreRatios, savedNvlEcoreCounts,
            savedNvlPcoreRatiosCu1, savedNvlPcoreCountsCu1,
            savedNvlEcoreRatiosCu1, savedNvlEcoreCountsCu1,
            savedPerCoreIds, savedPerCoreRatios};

    auto clampEcoresTo8 = [&]() -> int {
        const std::vector<int> ecore8(8u, 8);
        if (cfg.gen == S05IntelGen::NovaLake) {
            if (cfg.ecoreCpus.empty()) return 0;
            int rc = s05SetNvlOcTurboRatioLimits(bus, true, primaryCu, ecore8, savedNvlEcoreCounts, cfg.limits);
            if (rc != 0) return rc;
            if (dualCu) {
                rc = s05SetNvlOcTurboRatioLimits(bus, true, secondaryCu, ecore8, savedNvlEcoreCountsCu1, cfg.limits);
                if (rc != 0) return rc;
            }
            return 0;
        }
        if (haveSaved650) {
            return bus.msrWrite(0u, kMsrAtomTurboRatioLimit, packOctetRatios(ecore8));
        }
        return 0;
    };

    // Helper to sample one ratio on a CPU (supports NVL 8x/4x averaging, 0x198 zero-freq fallback, cfg.useNvlAdc)
    auto sampleCpu = [&](unsigned cpu, int requestedRatio, int coreTag,
                         int avgSamples, double granularMinus, VfCurveSample &out) -> int {
        const int cp = bus.checkpoint();
        if (cp != 0) return cp;
        if (isCancelled(cancelled)) return -ECANCELED;

        const std::uint64_t perfCtl = static_cast<std::uint64_t>(requestedRatio & 0xff) << 8;
        const int wrc = bus.msrWrite(cpu, kMsrPerfCtl, perfCtl);
        if (wrc != 0) return wrc;

        const int drc = bus.clock().delayUs(1000u);
        if (drc != 0) return drc;
        if (isCancelled(cancelled)) return -ECANCELED;

        out.coreIndex = coreTag;
        if (cfg.gen == S05IntelGen::ArrowLake || cfg.gen == S05IntelGen::NovaLake) {
            const int numReads = (cfg.gen == S05IntelGen::NovaLake && avgSamples > 1) ? avgSamples : 1;
            int voltSum = 0;
            double lastFMhz = 0.0;
            for (int si = 0; si < numReads; ++si) {
                if (isCancelled(cancelled)) return -ECANCELED;
                double fMhz = 0.0;
                int mv = 0;
                const int rrc = s05ReadCorePllRatioVoltage(bus, cpu, fMhz, mv);
                if (rrc != 0) return rrc;
                if (fMhz <= 0.0) {
                    // ELF 0x198 zero-freq fallback subtracting granular_frequency_minus / 100.0
                    std::uint64_t raw198 = 0u;
                    const int fbRc = bus.msrRead(cpu, kMsrPerfStatus, raw198);
                    if (fbRc != 0) return fbRc;
                    double effRatio = static_cast<double>(decodeMsr198Ratio(raw198)) - (granularMinus / 100.0);
                    if (effRatio < 0.0) effRatio = 0.0;
                    fMhz = effRatio * bclk;
                    if (mv == 0) {
                        mv = decodeMsr198VoltMv(raw198);
                    }
                }
                if (cfg.gen == S05IntelGen::NovaLake && cfg.useNvlAdc && cfg.nvlAdcReader) {
                    int adcMv = 0;
                    const int arc = cfg.nvlAdcReader(cpu, adcMv);
                    if (arc != 0) return arc;
                    mv = adcMv;
                }
                voltSum += mv;
                lastFMhz = fMhz;
            }
            out.freqMhz = roundDoubleToIntClamped(lastFMhz, 0, 200000);
            out.ratio = roundDoubleToIntClamped(lastFMhz / bclk, 0, 1000);
            out.voltMv = voltSum / numReads;
        } else {
            std::uint64_t raw198 = 0u;
            const int rrc = bus.msrRead(cpu, kMsrPerfStatus, raw198);
            if (rrc != 0) return rrc;
            out.ratio = decodeMsr198Ratio(raw198);
            out.freqMhz = roundDoubleToIntClamped(static_cast<double>(out.ratio) * bclk, 0, 200000);
            out.voltMv = decodeMsr198VoltMv(raw198);
        }
        return 0;
    };

    // 3. Execute Requested Sweep Mode(s)
    if (!cfg.perCoreMode) {
        // Mode 1: Big / P-Core Sweep
        const int ecClampBigRc = clampEcoresTo8();
        if (ecClampBigRc != 0) {
            res.error = ecClampBigRc;
            return res;
        }
        const unsigned bigCpu = !cfg.pcoreCpus.empty() ? cfg.pcoreCpus[0] : 0u;
        for (std::size_t i = 0u; i < cfg.sweepRatios.size(); ++i) {
            const int targetR = cfg.sweepRatios[i];
            if (cfg.gen == S05IntelGen::NovaLake) {
                if (!cfg.pcoreCpus.empty()) {
                    const std::vector<int> bigRatios(8u, targetR);
                    int trc = s05SetNvlOcTurboRatioLimits(bus, false, primaryCu,
                                                          bigRatios, savedNvlPcoreCounts, cfg.limits);
                    if (trc != 0) { res.error = trc; return res; }
                    if (dualCu) {
                        trc = s05SetNvlOcTurboRatioLimits(bus, false, secondaryCu,
                                                          bigRatios, savedNvlPcoreCountsCu1, cfg.limits);
                        if (trc != 0) { res.error = trc; return res; }
                    }
                    std::vector<std::uint32_t> pIds;
                    pIds.reserve(cfg.pcoreCpus.size());
                    for (std::size_t pi = 0u; pi < cfg.pcoreCpus.size(); ++pi) {
                        pIds.push_back(resolveCoreIdForIndex(pi, cfg.pcoreCpus[pi]));
                    }
                    trc = s05WritePerCoreRatioLimits(bus, cfg.gen, primaryCu, pIds,
                                                     std::vector<int>(cfg.pcoreCpus.size(), targetR),
                                                     cfg.mode, cfg.limits);
                    if (trc != 0) { res.error = trc; return res; }
                }
            } else {
                const int w1ad = bus.msrWrite(0u, kMsrTurboRatioLimit,
                                              packOctetRatios(std::vector<int>(8u, targetR)));
                if (w1ad != 0) { res.error = w1ad; return res; }
                if (!cfg.pcoreCpus.empty()) {
                    std::vector<std::uint32_t> pIds(cfg.pcoreCpus.begin(), cfg.pcoreCpus.end());
                    const int pcRc = s05WritePerCoreRatioLimits(
                        bus, cfg.gen, 0, pIds, std::vector<int>(pIds.size(), targetR), cfg.mode, cfg.limits);
                    if (pcRc != 0) { res.error = pcRc; return res; }
                }
            }

            VfCurveSample s;
            const int bigAvg = (cfg.gen == S05IntelGen::NovaLake) ? 8 : 1;
            const int rc = sampleCpu(bigCpu, targetR, -1, bigAvg, 0.0, s);
            if (rc != 0) {
                res.error = rc;
                return res;
            }
            res.bigSamples.push_back(s);
        }

        // Mode 2: Ring Sweep
        if (cfg.includeRing) {
            const int ecClampRingRc = clampEcoresTo8();
            if (ecClampRingRc != 0) {
                res.error = ecClampRingRc;
                return res;
            }
            const int disRc = s05SetRingDownbinDisable(bus, true, cfg.mode, cfg.limits);
            if (disRc != 0) {
                res.error = disRc;
                return res;
            }
            ringDownbinDisabled = true;

            for (std::size_t i = 0u; i < cfg.sweepRatios.size(); ++i) {
                if (isCancelled(cancelled)) {
                    res.error = -ECANCELED;
                    return res;
                }
                const int targetR = cfg.sweepRatios[i];
                if (cfg.gen == S05IntelGen::NovaLake) {
                    // ELF NVL_MEM_CFG::set_ufs_min_max_ratio(0x24d580): per-CU MSR 0x620 RMW
                    int ufsRc = s05SetNvlUfsMinMaxRatio(bus, cfg.ringCpuCu0, targetR, targetR);
                    if (ufsRc != 0) { res.error = ufsRc; return res; }
                    if (dualCu) {
                        ufsRc = s05SetNvlUfsMinMaxRatio(bus, cfg.ringCpuCu1, targetR, targetR);
                        if (ufsRc != 0) { res.error = ufsRc; return res; }
                    }
                    const int drc = bus.clock().delayUs(1000u);
                    if (drc != 0) { res.error = drc; return res; }
                    std::uint64_t raw621 = 0u;
                    const int rrc = bus.msrRead(cfg.ringCpuCu0, kMsrUncorePerfStatus, raw621);
                    if (rrc != 0) { res.error = rrc; return res; }
                    VfCurveSample s;
                    s.coreIndex = -1;
                    s.ratio = decodeMsr621RingRatio(raw621);
                    s.freqMhz = roundDoubleToIntClamped(static_cast<double>(s.ratio) * bclk, 0, 200000);
                    s.voltMv = decodeMsr621RingVoltMv(raw621);
                    res.ringSamples.push_back(s);
                } else {
                    // Non-NVL Wr_Ratio_cache (0x382be0): OCMB 0x80000210/0x80000211 RMW + MSR 0x620 RMW
                    const OcmbReply cacheRd = s05OcmbTransfer(bus, 0u, 0x80000210u, 0u, true, cfg.limits);
                    if (cacheRd.error != 0) { res.error = cacheRd.error; return res; }
                    if (cacheRd.status == 0u) {
                        const std::uint32_t nextCacheLo =
                            (cacheRd.dataLo & ~0xffu) | (static_cast<std::uint32_t>(targetR) & 0xffu);
                        const OcmbReply cacheWr = s05OcmbTransfer(bus, 0u, 0x80000211u, nextCacheLo, true, cfg.limits);
                        if (cacheWr.error != 0) { res.error = cacheWr.error; return res; }
                        if (cfg.mode == S05ExecutionMode::SafeHardwareWrite && cacheWr.status != 0u) {
                            res.error = -EIO;
                            return res;
                        }
                    }

                    std::uint64_t cur620 = 0u;
                    (void)bus.msrRead(0u, kMsrUncoreRatioLimit, cur620);
                    const std::uint64_t r7 = static_cast<std::uint64_t>(targetR & 0x7f);
                    const std::uint64_t next620 = (cur620 & ~UINT64_C(0xffff)) | r7 | (r7 << 8);
                    const int wrc = bus.msrWrite(0u, kMsrUncoreRatioLimit, next620);
                    if (wrc != 0) { res.error = wrc; return res; }

                    if (cfg.gen != S05IntelGen::ArrowLake) {
                        const int w1ad = bus.msrWrite(0u, kMsrTurboRatioLimit,
                                                      packOctetRatios(std::vector<int>(8u, targetR)));
                        if (w1ad != 0) { res.error = w1ad; return res; }
                    }

                    // Bounded Read_Ring_Ratio settling poll (up to 20 iterations, exits on 1st match)
                    std::uint64_t raw621 = 0u;
                    const int maxPollIters = (cfg.gen != S05IntelGen::ArrowLake) ? 20 : 1;
                    for (int pollIter = 0; pollIter < maxPollIters; ++pollIter) {
                        if (isCancelled(cancelled)) { res.error = -ECANCELED; return res; }
                        const int drc = bus.clock().delayUs(1000u);
                        if (drc != 0) { res.error = drc; return res; }
                        const int rrc = bus.msrRead(0u, kMsrUncorePerfStatus, raw621);
                        if (rrc != 0) { res.error = rrc; return res; }
                        if (decodeMsr621RingRatio(raw621) == targetR) {
                            break;
                        }
                    }
                    VfCurveSample s;
                    s.coreIndex = -1;
                    s.ratio = decodeMsr621RingRatio(raw621);
                    s.freqMhz = roundDoubleToIntClamped(static_cast<double>(s.ratio) * bclk, 0, 200000);
                    s.voltMv = decodeMsr621RingVoltMv(raw621);
                    res.ringSamples.push_back(s);
                }
            }
        }

        // Mode 3: Atom / E-Core Sweep
        if (cfg.includeAtom) {
            const unsigned atomCpu = (cfg.atomSampleCpu != 0u)
                                         ? cfg.atomSampleCpu
                                         : (!cfg.ecoreCpus.empty() ? cfg.ecoreCpus[0] : 0u);
            for (std::size_t i = 0u; i < cfg.sweepRatios.size(); ++i) {
                if (isCancelled(cancelled)) {
                    res.error = -ECANCELED;
                    return res;
                }
                const int targetR = cfg.sweepRatios[i];
                const std::vector<int> atomRatios(8u, targetR);
                if (cfg.gen == S05IntelGen::NovaLake) {
                    int trc = s05SetNvlOcTurboRatioLimits(bus, true, primaryCu,
                                                          atomRatios, savedNvlEcoreCounts, cfg.limits);
                    if (trc != 0) { res.error = trc; return res; }
                    if (dualCu) {
                        trc = s05SetNvlOcTurboRatioLimits(bus, true, secondaryCu,
                                                          atomRatios, savedNvlEcoreCountsCu1, cfg.limits);
                        if (trc != 0) { res.error = trc; return res; }
                    }
                } else {
                    const int wrc = bus.msrWrite(0u, kMsrAtomTurboRatioLimit, packOctetRatios(atomRatios));
                    if (wrc != 0) {
                        res.error = wrc;
                        return res;
                    }
                }
                VfCurveSample s;
                const int atomAvg = (cfg.gen == S05IntelGen::NovaLake) ? 4 : 1;
                const int rc = sampleCpu(atomCpu, targetR, -1, atomAvg, 0.0, s);
                if (rc != 0) {
                    res.error = rc;
                    return res;
                }
                res.atomSamples.push_back(s);
            }
        }

        s05SortVfCurveSamples(res.bigSamples, cfg.mode);
        s05SortVfCurveSamples(res.ringSamples, cfg.mode);
        s05SortVfCurveSamples(res.atomSamples, cfg.mode);

        // Build VF_Curve.csv & formatted text
        res.csvFilename = "VF_Curve.csv";
        std::ostringstream csv;
        std::ostringstream txt;
        csv.imbue(std::locale::classic());
        txt.imbue(std::locale::classic());
        csv << "Domain,Freq,Volt\n";
        for (std::size_t i = 0u; i < res.bigSamples.size(); ++i) {
            csv << "Big," << res.bigSamples[i].freqMhz << "," << res.bigSamples[i].voltMv << "\n";
            txt << "Big  " << s05AlignFreq(res.bigSamples[i].freqMhz) << " MHz : "
                << res.bigSamples[i].voltMv << " mV\n";
        }
        for (std::size_t i = 0u; i < res.ringSamples.size(); ++i) {
            csv << "Ring," << res.ringSamples[i].freqMhz << "," << res.ringSamples[i].voltMv << "\n";
            txt << "Ring " << s05AlignFreq(res.ringSamples[i].freqMhz) << " MHz : "
                << res.ringSamples[i].voltMv << " mV\n";
        }
        for (std::size_t i = 0u; i < res.atomSamples.size(); ++i) {
            csv << "Atom," << res.atomSamples[i].freqMhz << "," << res.atomSamples[i].voltMv << "\n";
            txt << "Atom " << s05AlignFreq(res.atomSamples[i].freqMhz) << " MHz : "
                << res.atomSamples[i].voltMv << " mV\n";
        }
        res.csvContent = csv.str();
        res.formattedText = txt.str();
        return res;
    }

    // Modes 4, 5, 6: Per-Core Sweep (Legacy/ADL/RPL and unified ARL/NVL)
    const std::vector<int> cores = cfg.coreIds.empty() ? std::vector<int>{0} : cfg.coreIds;
    for (std::size_t ci = 0u; ci < cores.size(); ++ci) {
        if (cores[ci] < 0) {
            res.error = -EINVAL;
            return res;
        }
        const unsigned cpu = static_cast<unsigned>(cores[ci]);

        // Park all non-target P-cores at 0x22 (34x) so only the tested core dictates rail VID
        if (!cfg.pcoreCpus.empty()) {
            std::vector<std::uint32_t> parkIds;
            std::vector<int> parkRatios;
            for (std::size_t pi = 0u; pi < cfg.pcoreCpus.size(); ++pi) {
                if (cfg.pcoreCpus[pi] == cpu) continue;
                parkIds.push_back(resolveCoreIdForIndex(pi, cfg.pcoreCpus[pi]));
                parkRatios.push_back(0x22);
            }
            if (!parkIds.empty()) {
                const int parkRc = s05WritePerCoreRatioLimits(
                    bus, cfg.gen, primaryCu, parkIds, parkRatios, cfg.mode, cfg.limits);
                if (parkRc != 0) { res.error = parkRc; return res; }
            }
        }

        const double granMinus = (ci < cfg.granularMinusCents.size() &&
                                  std::isfinite(cfg.granularMinusCents[ci]))
                                     ? cfg.granularMinusCents[ci]
                                     : 0.0;

        std::vector<VfCurveSample> coreBatch;
        for (std::size_t ri = 0u; ri < cfg.sweepRatios.size(); ++ri) {
            const int targetR = cfg.sweepRatios[ri];
            if (!cfg.pcoreCpus.empty()) {
                if (cfg.gen != S05IntelGen::NovaLake) {
                    const int w1ad = bus.msrWrite(0u, kMsrTurboRatioLimit,
                                                  packOctetRatios(std::vector<int>(8u, targetR)));
                    if (w1ad != 0) { res.error = w1ad; return res; }
                }
                std::uint32_t targetId = static_cast<std::uint32_t>(cpu);
                for (std::size_t pi = 0u; pi < cfg.pcoreCpus.size(); ++pi) {
                    if (cfg.pcoreCpus[pi] == cpu) {
                        targetId = resolveCoreIdForIndex(pi, cpu);
                        break;
                    }
                }
                const int tgtRc = s05WritePerCoreRatioLimits(
                    bus, cfg.gen, primaryCu, {targetId}, {targetR}, cfg.mode, cfg.limits);
                if (tgtRc != 0) { res.error = tgtRc; return res; }
            }

            VfCurveSample s;
            const int rc = sampleCpu(cpu, targetR, cores[ci], 1, granMinus, s);
            if (rc != 0) {
                res.error = rc;
                return res;
            }
            coreBatch.push_back(s);
        }
        s05SortVfCurveSamples(coreBatch, cfg.mode);
        for (std::size_t k = 0u; k < coreBatch.size(); ++k) {
            res.perCoreSamples.push_back(coreBatch[k]);
        }
    }

    std::ostringstream csv;
    std::ostringstream txt;
    csv.imbue(std::locale::classic());
    txt.imbue(std::locale::classic());
    csv << "Core,Freq,Volt\n";
    for (std::size_t i = 0u; i < res.perCoreSamples.size(); ++i) {
        csv << res.perCoreSamples[i].coreIndex << ","
            << res.perCoreSamples[i].freqMhz << ","
            << res.perCoreSamples[i].voltMv << "\n";
        txt << "Core" << res.perCoreSamples[i].coreIndex << " "
            << s05AlignFreq(res.perCoreSamples[i].freqMhz) << " MHz : "
            << res.perCoreSamples[i].voltMv << " mV\n";
    }
    res.formattedText = txt.str();

    // Hazard #21b (arl_csv_discarded):
    // In FaithfulElfReplay, arl_percore_core_loop_done (0x8f2c50) discards CSV on ARL/NVL!
    const bool discardArlCsv = ((cfg.gen == S05IntelGen::ArrowLake || cfg.gen == S05IntelGen::NovaLake) &&
                                cfg.mode == S05ExecutionMode::FaithfulElfReplay);
    if (!discardArlCsv) {
        res.csvFilename = "PC_VF_Curve.csv";
        res.csvContent = csv.str();
    }
    return res;
}

int s05PollVfTraceSample(R8LowLevelBus &bus, S05IntelGen gen, unsigned cpu,
                         double bclkMhz, VfCurveSample &out) {
    out = VfCurveSample{};
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) return intelRc;
    const int cp = bus.checkpoint();
    if (cp != 0) return cp;

    const double bclk = (std::isfinite(bclkMhz) && bclkMhz >= 20.0 && bclkMhz <= 700.0)
                            ? bclkMhz
                            : 100.0;
    out.coreIndex = static_cast<int>(cpu);

    if (gen == S05IntelGen::ArrowLake || gen == S05IntelGen::NovaLake) {
        double fMhz = 0.0;
        int mv = 0;
        const int rc = s05ReadCorePllRatioVoltage(bus, cpu, fMhz, mv);
        if (rc != 0) return rc;
        out.freqMhz = roundDoubleToIntClamped(fMhz, 0, 200000);
        out.ratio = roundDoubleToIntClamped(fMhz / bclk, 0, 1000);
        out.voltMv = mv;
        return 0;
    }

    std::uint64_t raw198 = 0;
    const int rc = bus.msrRead(cpu, kMsrPerfStatus, raw198);
    if (rc != 0) return rc;
    out.ratio = decodeMsr198Ratio(raw198);
    out.freqMhz = roundDoubleToIntClamped(static_cast<double>(out.ratio) * bclk, 0, 200000);
    out.voltMv = decodeMsr198VoltMv(raw198);
    return 0;
}

S05VfTraceSession::S05VfTraceSession(S05IntelGen gen, unsigned cpu, double bclkMhz,
                                     S05ExecutionMode mode)
    : gen_(gen), cpu_(cpu), bclkMhz_(bclkMhz), mode_(mode),
      canStart_(false), stopRequested_(false), running_(true) {}

S05VfTraceSession::~S05VfTraceSession() {
    shutdown();
}

void S05VfTraceSession::setCanStart(bool ready) {
    canStart_.store(ready);
}

void S05VfTraceSession::requestStop() {
    stopRequested_.store(true);
}

bool S05VfTraceSession::stopRequested() const {
    return stopRequested_.load();
}

bool S05VfTraceSession::isRunning() const {
    return running_;
}

int S05VfTraceSession::step(R8LowLevelBus &bus, VfCurveSample &out) {
    if (!running_ || stopRequested_.load()) {
        running_ = false;
        return -ECANCELED;
    }
    const int intelRc = r8RequireIntelCpu(bus);
    if (intelRc != 0) {
        running_ = false;
        return intelRc;
    }
    if (!canStart_.load()) {
        // Hazard #22 (vf_trace_ui_thread_usleep_1s):
        // Safe returns -EAGAIN immediately (0 us sleep); Faithful reproduces 1s UI stall.
        if (mode_ == S05ExecutionMode::FaithfulElfReplay) {
            const int drc = bus.clock().delayUs(1000000u);
            if (drc != 0) return drc;
        }
        return -EAGAIN;
    }
    return s05PollVfTraceSample(bus, gen_, cpu_, bclkMhz_, out);
}

void S05VfTraceSession::shutdown() {
    stopRequested_.store(true);
    canStart_.store(false);
    running_ = false;
}

// ===========================================================================
// 7. Modular Board Panel Registry Export (11 Actions)
// ===========================================================================

PanelActionTable r84S05Actions() {
    static const PanelAction actions[] = {
        {"z790",   "s05-octvb-cml-apply",          true,  decodeS05OctvbCmlApply},
        {"z790",   "s05-octvb3-apply",             true,  decodeS05Octvb3Apply},
        {"arl",    "s05-octvb4-apply",             true,  decodeS05Octvb4Apply},
        {"nvl",    "s05-octvb5-apply",             true,  decodeS05Octvb5Apply},
        {"z790",   "s05-vfpoints-core-apply",      true,  decodeS05VfPointsCoreApply},
        {"global", "s05-vfpoints-ring-apply",      true,  decodeS05VfPointsRingApply},
        {"arl",    "s05-vfpoints-arl-apply",       true,  decodeS05VfPointsArlApply},
        {"nvl",    "s05-vfpoints-nvl-apply",       true,  decodeS05VfPointsNvlApply},
        {"z790",   "s05-target-diesense-propose",  true,  decodeS05TargetDieSensePropose},
        {"global", "s05-vf-curve-sweep",           false, decodeS05VfCurveSweep},
        {"global", "s05-vf-trace-poll",            false, decodeS05VfTracePoll}
    };
    return PanelActionTable{actions, sizeof(actions) / sizeof(actions[0])};
}

} }
