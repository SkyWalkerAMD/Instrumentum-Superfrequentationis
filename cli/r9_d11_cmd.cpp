// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d11_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/board_panel.h"
#include "core/bounded_json.h"
#include "core/r84_s07_ui_util.h"
#include "core/r9_live_transport.h"
#include "core/r9_parity_catalog.h"
#include "platform/linux_r9_devices.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <memory>
#include <ostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace cli {

namespace {

using core::capture_json::Json;

const char *const kCmdUiUtil = "r9-ui-util";
const char *const kFeatureIdD11 = "r9.d11.ui_util";
const char *const kDomainD11 = "D11";

struct LiveAmdDetectResult {
    bool detected;
    bool isAmd;

    LiveAmdDetectResult() : detected(false), isAmd(false) {}
};

LiveAmdDetectResult detectLiveVClampAmdHost(core::R8LowLevelBus *lowLevel) {
    LiveAmdDetectResult r;
    if (!lowLevel) return r;
    std::uint32_t idReg = 0u;
    if (lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, idReg) == 0 &&
        idReg != 0u && idReg != 0xFFFFFFFFu) {
        const std::uint16_t vendor = static_cast<std::uint16_t>(idReg & 0xFFFFu);
        if (vendor == 0x1022u || vendor == 0x1002u) {
            r.detected = true;
            r.isAmd = true;
            return r;
        }
        if (vendor == 0x8086u) {
            r.detected = true;
            r.isAmd = false;
            return r;
        }
    }
    const core::CpuIdReply r0 = lowLevel->cpuid(0u, 0x00000000u, 0u);
    if (r0.error == 0 && (r0.words[1] != 0u || r0.words[2] != 0u || r0.words[3] != 0u)) {
        r.detected = true;
        r.isAmd = (r0.words[1] == 0x68747541u &&  // "Auth"
                   r0.words[3] == 0x69746e65u &&  // "enti"
                   r0.words[2] == 0x444d4163u);   // "cAMD"
        return r;
    }
    return r;
}

std::string trimCopy(const std::string &s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1u);
}

const char *modeName(core::R84S07Mode mode) {
    return (mode == core::R84S07Mode::FaithfulElfReplay) ? "replay" : "safe";
}

bool parseS07Mode(const R9CliOptions &opts,
                  core::R84S07Mode &outMode,
                  std::string &errorOut) {
    outMode = core::R84S07Mode::SafeHardwareMode;
    if (!opts.hasValue("--mode")) return true;
    const std::string v = opts.getString("--mode");
    if (v == "safe") {
        outMode = core::R84S07Mode::SafeHardwareMode;
        return true;
    }
    if (v == "replay") {
        outMode = core::R84S07Mode::FaithfulElfReplay;
        return true;
    }
    errorOut = "Invalid --mode value (expected 'safe' or 'replay'): " + v;
    return false;
}

const char *vclampZoneName(core::R84VClampZone z) {
    switch (z) {
    case core::R84VClampZone::WithinRange: return "within_range";
    case core::R84VClampZone::AboveVMax: return "above_vmax";
    case core::R84VClampZone::BelowVMin: return "below_vmin";
    }
    return "unknown";
}

const char *platformName(core::R84AffinityPlatform p) {
    switch (p) {
    case core::R84AffinityPlatform::IntelAdlRpl: return "intel-adl";
    case core::R84AffinityPlatform::IntelSpr: return "intel-spr";
    case core::R84AffinityPlatform::AmdRaphaelTr5: return "amd-tr5";
    }
    return "unknown";
}

bool parseAffinityPlatform(const std::string &text,
                           core::R84AffinityPlatform &out,
                           std::string &errorOut) {
    if (text == "intel-adl" || text == "intel-rpl" || text == "adl" || text == "rpl") {
        out = core::R84AffinityPlatform::IntelAdlRpl;
        return true;
    }
    if (text == "intel-spr" || text == "spr") {
        out = core::R84AffinityPlatform::IntelSpr;
        return true;
    }
    if (text == "amd" || text == "amd-raphael" || text == "amd-tr5" || text == "tr5") {
        out = core::R84AffinityPlatform::AmdRaphaelTr5;
        return true;
    }
    errorOut = "Invalid --platform value (expected intel-adl, intel-spr, or amd-tr5): " + text;
    return false;
}

bool parseOcProfileWparam(const std::string &text, int &outWparam, std::string &errorOut) {
    if (text == "ctl-d" || text == "7") { outWparam = 7; return true; }
    if (text == "ctl-e" || text == "8") { outWparam = 8; return true; }
    if (text == "ctl-f" || text == "9") { outWparam = 9; return true; }
    errorOut = "Invalid --profile value (expected ctl-d, ctl-e, ctl-f, or 7..9): " + text;
    return false;
}

bool parseAltHotkeyWparam(const std::string &text, int &outWparam, std::string &errorOut) {
    if (text == "alt-d" || text == "4") { outWparam = 4; return true; }
    if (text == "alt-e" || text == "5") { outWparam = 5; return true; }
    if (text == "alt-f" || text == "6") { outWparam = 6; return true; }
    errorOut = "Invalid --hotkey value (expected alt-d, alt-e, alt-f, or 4..6): " + text;
    return false;
}

std::string normalizeThreadDelimiters(const std::string &raw) {
    std::string out = raw;
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (out[i] == ',') out[i] = ' ';
    }
    return out;
}

bool parseCpuIdList(const std::string &text,
                    std::vector<unsigned> &out,
                    std::string &errorOut) {
    out.clear();
    const std::string normalized = normalizeThreadDelimiters(text);
    const std::string trimmed = trimCopy(normalized);
    if (trimmed.empty()) {
        errorOut = "CPU list must not be empty";
        return false;
    }
    std::istringstream iss(trimmed);
    std::string tok;
    while (iss >> tok) {
        std::uint64_t val = 0;
        if (!R9CliOptions::parseUInt64(tok, val, 1048575u)) {
            errorOut = "Invalid CPU ID in list: " + tok;
            out.clear();
            return false;
        }
        out.push_back(static_cast<unsigned>(val));
    }
    if (out.empty()) {
        errorOut = "CPU list must not be empty";
        return false;
    }
    return true;
}

bool parseDoubleList(const std::string &text,
                     std::vector<double> &out,
                     std::string &errorOut) {
    out.clear();
    const std::string normalized = normalizeThreadDelimiters(text);
    const std::string trimmed = trimCopy(normalized);
    if (trimmed.empty()) {
        errorOut = "Numeric list must not be empty";
        return false;
    }
    std::istringstream iss(trimmed);
    std::string tok;
    while (iss >> tok) {
        double v = 0.0;
        if (!R9CliOptions::parseDouble(tok, v, -1e6, 1e6)) {
            errorOut = "Invalid floating-point number in list: " + tok;
            out.clear();
            return false;
        }
        out.push_back(v);
    }
    return !out.empty();
}

bool parseCurvesSpec(const std::string &text,
                     std::vector<std::vector<core::R84Point2D>> &outCurves,
                     std::string &errorOut) {
    outCurves.clear();
    const std::string trimmed = trimCopy(text);
    if (trimmed.empty()) {
        errorOut = "Point specification must not be empty";
        return false;
    }

    std::size_t curveStart = 0;
    while (curveStart <= trimmed.size()) {
        const std::size_t semi = trimmed.find(';', curveStart);
        const std::string curveStr = trimCopy(
            (semi == std::string::npos)
                ? trimmed.substr(curveStart)
                : trimmed.substr(curveStart, semi - curveStart));
        if (curveStr.empty()) {
            errorOut = "Empty curve segment in --points";
            outCurves.clear();
            return false;
        }
        std::vector<core::R84Point2D> pts;
        std::size_t ptStart = 0;
        while (ptStart <= curveStr.size()) {
            const std::size_t comma = curveStr.find(',', ptStart);
            const std::string pairStr = trimCopy(
                (comma == std::string::npos)
                    ? curveStr.substr(ptStart)
                    : curveStr.substr(ptStart, comma - ptStart));
            const std::size_t colon = pairStr.find(':');
            if (pairStr.empty() || colon == std::string::npos ||
                pairStr.find(':', colon + 1u) != std::string::npos) {
                errorOut = "Expected X:Y point in --points, got: " + pairStr;
                outCurves.clear();
                return false;
            }
            double x = 0.0;
            double y = 0.0;
            if (!R9CliOptions::parseDouble(pairStr.substr(0, colon), x, -1e12, 1e12) ||
                !R9CliOptions::parseDouble(pairStr.substr(colon + 1u), y, -1e12, 1e12)) {
                errorOut = "Invalid numeric coordinates in --points: " + pairStr;
                outCurves.clear();
                return false;
            }
            pts.push_back(core::R84Point2D(x, y));
            if (comma == std::string::npos) break;
            ptStart = comma + 1u;
        }
        if (pts.empty()) {
            errorOut = "Curve has zero points";
            outCurves.clear();
            return false;
        }
        outCurves.push_back(pts);
        if (semi == std::string::npos) break;
        curveStart = semi + 1u;
    }
    return !outCurves.empty();
}

std::string jsonUintVector(const std::vector<unsigned> &vals) {
    std::vector<std::string> items;
    items.reserve(vals.size());
    for (std::size_t i = 0; i < vals.size(); ++i) {
        items.push_back(number(static_cast<double>(vals[i])));
    }
    return array(items);
}

std::string jsonUint32Vector(const std::vector<std::uint32_t> &vals) {
    std::vector<std::string> items;
    items.reserve(vals.size());
    for (std::size_t i = 0; i < vals.size(); ++i) {
        items.push_back(number(static_cast<double>(vals[i])));
    }
    return array(items);
}

std::string jsonMaskWordsHex(const std::vector<std::uint64_t> &words) {
    std::vector<std::string> items;
    items.reserve(words.size());
    for (std::size_t i = 0; i < words.size(); ++i) {
        items.push_back(quote(r9HexString(words[i], 8u)));
    }
    return array(items);
}

std::string jsonStringVector(const std::vector<std::string> &vals) {
    std::vector<std::string> items;
    items.reserve(vals.size());
    for (std::size_t i = 0; i < vals.size(); ++i) {
        items.push_back(quote(vals[i]));
    }
    return array(items);
}

std::string jsonColorObject(const core::R84ColorRgb &c) {
    return object({
        {"r", number(static_cast<double>(c.r))},
        {"g", number(static_cast<double>(c.g))},
        {"b", number(static_cast<double>(c.b))},
        {"valid", boolean(c.valid)}
    });
}

std::string jsonPointObject(const core::R84Point2D &p) {
    return object({
        {"x", number(p.x)},
        {"y", number(p.y)}
    });
}

std::string jsonBoundsObject(const core::R84CurveBounds &b) {
    return object({
        {"valid", boolean(b.valid)},
        {"min_x", number(b.minX)},
        {"max_x", number(b.maxX)},
        {"min_y", number(b.minY)},
        {"max_y", number(b.maxY)},
        {"span_x", number(b.spanX)},
        {"span_y", number(b.spanY)}
    });
}

std::string jsonPlotAuditObject(const core::R84PlotTeardownAudit &a) {
    return object({
        {"uninit_member38_guarded", boolean(a.uninitMember38Guarded)},
        {"leaked_last_pos", boolean(a.leakedLastPos)},
        {"legacy_would_delete_uninit_ptr38", boolean(a.legacyWouldDeleteUninitPtr38)}
    });
}

std::string jsonBoardPanelFields(const std::vector<core::BoardPanelField> &fields) {
    std::vector<std::string> items;
    items.reserve(fields.size());
    for (std::size_t i = 0; i < fields.size(); ++i) {
        items.push_back(object({
            {"control", quote(fields[i].control)},
            {"label", quote(fields[i].label)},
            {"raw", quote(fields[i].raw)},
            {"display", quote(fields[i].display)},
            {"visible", boolean(fields[i].visible)}
        }));
    }
    return array(items);
}

std::string jsonClassInventory() {
    const auto &inv = core::r84S07ClassInventory();
    std::vector<std::string> items;
    items.reserve(inv.size());
    for (std::size_t i = 0; i < inv.size(); ++i) {
        items.push_back(object({
            {"class_name", quote(inv[i].className ? inv[i].className : "")},
            {"super_class", quote(inv[i].superClass ? inv[i].superClass : "")},
            {"is_qobject", boolean(inv[i].isQObject)},
            {"elf_sizeof", quote(r9HexString(inv[i].elfSizeOf, 0u))},
            {"primary_ctor_va", quote(inv[i].primaryCtorVa ? inv[i].primaryCtorVa : "")},
            {"action_name", inv[i].actionName ? quote(inv[i].actionName) : std::string("null")},
            {"safety_summary", quote(inv[i].safetySummary ? inv[i].safetySummary : "")}
        }));
    }
    return array(items);
}

bool parseJsonFile(const std::string &path,
                   std::string &rawTextOut,
                   Json &rootOut,
                   std::string &errorOut,
                   int &errnoOut) {
    errnoOut = r9ReadCaptureFileText(path, rawTextOut, errorOut);
    if (errnoOut != 0) return false;
    try {
        core::capture_json::Parser parser(rawTextOut, kR9MaxCaptureFileBytes, 65536u);
        rootOut = parser.parse();
        if (rootOut.kind != Json::Object) {
            errorOut = "Capture JSON root must be an object";
            errnoOut = -EINVAL;
            return false;
        }
        return true;
    } catch (const std::exception &ex) {
        errorOut = std::string("Invalid capture JSON: ") + ex.what();
        errnoOut = -EINVAL;
        return false;
    }
}

bool isBoardPanelCaptureObject(const Json &root) {
    return root.kind == Json::Object &&
           root.has("schema") &&
           root.has("board") &&
           root.has("action") &&
           root.has("pci_vendor") &&
           root.has("inputs");
}

double jsonToDouble(const Json &v, const char *fieldName) {
    if (v.kind != Json::Number || v.text.empty()) {
        throw std::invalid_argument(std::string("Expected JSON number for ") + fieldName);
    }
    double out = 0.0;
    if (!R9CliOptions::parseDouble(v.text, out)) {
        throw std::invalid_argument(std::string("Invalid JSON number for ") + fieldName);
    }
    return out;
}

bool jsonToBool(const Json &v, const char *fieldName) {
    if (v.kind != Json::Boolean) {
        throw std::invalid_argument(std::string("Expected JSON boolean for ") + fieldName);
    }
    return v.text == "true";
}

std::string jsonToString(const Json &v, const char *fieldName) {
    if (v.kind != Json::String) {
        throw std::invalid_argument(std::string("Expected JSON string for ") + fieldName);
    }
    return v.text;
}

std::uint64_t jsonToUInt64Flex(const Json &v,
                               const char *fieldName,
                               std::uint64_t maxVal = ~static_cast<std::uint64_t>(0)) {
    std::uint64_t out = 0;
    if (v.kind == Json::Number) {
        if (!R9CliOptions::parseUInt64(v.text, out, maxVal)) {
            throw std::invalid_argument(std::string("Invalid unsigned integer for ") + fieldName);
        }
        return out;
    }
    if (v.kind == Json::String) {
        if (!R9CliOptions::parseUInt64(v.text, out, maxVal) &&
            !R9CliOptions::parseHex64(v.text, out, maxVal)) {
            throw std::invalid_argument(std::string("Invalid hex/unsigned string for ") + fieldName);
        }
        return out;
    }
    throw std::invalid_argument(std::string("Expected number or hex string for ") + fieldName);
}

std::int64_t jsonToInt64(const Json &v,
                         const char *fieldName,
                         std::int64_t minVal,
                         std::int64_t maxVal) {
    if (v.kind != Json::Number) {
        throw std::invalid_argument(std::string("Expected JSON integer for ") + fieldName);
    }
    std::int64_t out = 0;
    if (!R9CliOptions::parseInt64(v.text, out, minVal, maxVal)) {
        throw std::invalid_argument(std::string("Integer out of range for ") + fieldName);
    }
    return out;
}

bool processNameMatches(const std::string &procName, const std::string &filter) {
    if (filter.empty()) return true;
    if (procName == filter) return true;
    const std::string exeSuffix = ".exe";
    if (filter.size() > exeSuffix.size() &&
        filter.compare(filter.size() - exeSuffix.size(), exeSuffix.size(), exeSuffix) == 0) {
        if (procName == filter.substr(0, filter.size() - exeSuffix.size())) return true;
    }
    return false;
}

// Offline capture-backed R84ProcessAffinityBackend for affinity-apply --capture.
class CaptureAffinityBackend final : public core::R84ProcessAffinityBackend {
public:
    void addProcess(std::uint32_t pid, const std::string &name,
                    const std::vector<unsigned> &initialCpus = std::vector<unsigned>()) {
        procs_.push_back(core::R84ProcessEntry(pid, name));
        affinities_[pid] = initialCpus;
    }

    int listProcesses(std::vector<core::R84ProcessEntry> &out) override {
        out = procs_;
        return 0;
    }

    int setProcessAffinity(std::uint32_t pid, const core::R84CpuMask &mask) override {
        if (affinities_.find(pid) == affinities_.end()) return -ESRCH;
        if (mask.cpuIds.empty()) return -EINVAL;
        affinities_[pid] = mask.cpuIds;
        updatedPids_.push_back(pid);
        return 0;
    }

    const std::vector<std::uint32_t> &updatedPids() const { return updatedPids_; }

private:
    std::vector<core::R84ProcessEntry> procs_;
    std::map<std::uint32_t, std::vector<unsigned>> affinities_;
    std::vector<std::uint32_t> updatedPids_;
};

// Offline capture-backed R8EcTransport for vclamp-monitor --capture.
class CaptureEcTransport final : public core::R8EcTransport {
public:
    void setByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t val) {
        const std::uint16_t key = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(bank) << 8u) | offset);
        bytes_[key] = val;
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        const std::uint16_t key = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(bank) << 8u) | offset);
        const auto it = bytes_.find(key);
        if (it == bytes_.end()) {
            out = 0;
            return -ENOENT;
        }
        out = it->second;
        return 0;
    }

    int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return -EPERM; }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0; return -EOPNOTSUPP; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return -EPERM; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -EOPNOTSUPP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -EPERM; }

private:
    std::map<std::uint16_t, std::uint8_t> bytes_;
};

// Offline capture-backed R8LowLevelBus for intel-temp-freq --capture.
class CaptureMsrBus final : public core::R8LowLevelBus {
public:
    void setMsr(unsigned cpu, std::uint32_t reg, std::uint64_t val) {
        msrs_[std::make_pair(cpu, reg)] = val;
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return -EOPNOTSUPP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return -EPERM; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return -EOPNOTSUPP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return -EPERM; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0; return -EOPNOTSUPP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return -EPERM; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0;
        return -EOPNOTSUPP;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return -EPERM; }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        const auto it = msrs_.find(std::make_pair(cpu, reg));
        if (it == msrs_.end()) {
            out = 0;
            return -ENOENT;
        }
        out = it->second;
        return 0;
    }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return -EPERM; }
    core::CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        core::CpuIdReply r;
        r.error = -EOPNOTSUPP;
        return r;
    }
    core::R8Clock &clock() override { return clock_; }

private:
    core::R8SystemClock clock_;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs_;
};

#ifdef __linux__
std::vector<unsigned> resolveLinuxPhysicalCoreCpus() {
    std::vector<platform::LinuxCpuTopologyEntry> topo;
    if (platform::LinuxAffinityOps::queryOnlineTopology(topo) != 0 || topo.empty()) {
        return std::vector<unsigned>(1u, 0u);
    }
    std::set<std::pair<int, int>> seenCores;
    std::vector<unsigned> result;
    for (std::size_t i = 0; i < topo.size(); ++i) {
        if (!topo[i].online) continue;
        if (topo[i].physicalPackageId >= 0 && topo[i].coreId >= 0) {
            const std::pair<int, int> key(topo[i].physicalPackageId, topo[i].coreId);
            if (seenCores.insert(key).second) {
                result.push_back(topo[i].logicalCpu);
            }
        } else {
            result.push_back(topo[i].logicalCpu);
        }
    }
    if (result.empty()) result.push_back(0u);
    return result;
}

unsigned resolveLinuxLogicalCpuCount() {
    std::vector<platform::LinuxCpuTopologyEntry> topo;
    if (platform::LinuxAffinityOps::queryOnlineTopology(topo) != 0 || topo.empty()) {
        return 1u;
    }
    unsigned maxCpu = 0u;
    for (std::size_t i = 0; i < topo.size(); ++i) {
        if (topo[i].logicalCpu > maxCpu) maxCpu = topo[i].logicalCpu;
    }
    return maxCpu + 1u;
}
#endif

// ---------------------------------------------------------------------------
// Subcommand 1: font-size (FontControlWidget / R84FontControlModel)
// ---------------------------------------------------------------------------
int runFontSize(const std::vector<std::string> &args, std::ostream &out) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {"--json", "--clamp", "--old-elf-witness"};
    const std::vector<std::string> allowedKeys = {
        "--size", "--initial-size", "--family", "--mode", "--capture"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    core::R84S07Mode mode = core::R84S07Mode::SafeHardwareMode;
    if (!parseS07Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    std::int64_t initialPt = core::R84FontControlModel::kDefaultPointSize;
    if (!opts.getInt64("--initial-size", initialPt, parseErr, 1, 256, false,
                       core::R84FontControlModel::kDefaultPointSize)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    const bool clamp = opts.hasFlag("--clamp");
    const bool oldElfWitness = opts.hasFlag("--old-elf-witness");
    const std::string family = opts.getString("--family", "Sans Serif");

    if (opts.hasValue("--capture")) {
        std::string rawText;
        Json root;
        std::string capErr;
        int capRc = 0;
        if (!parseJsonFile(opts.getString("--capture"), rawText, root, capErr, capRc)) {
            return r9EmitEnvelope(out, args[0], 3, capRc, capErr, {
                {"subcommand", quote("font-size")},
                {"feature_id", quote(kFeatureIdD11)},
                {"domain", quote(kDomainD11)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        if (isBoardPanelCaptureObject(root)) {
            core::BoardPanelResult bp;
            if (opts.hasValue("--size")) {
                std::map<std::string, std::string> edits;
                edits["fontSizeInput"] = opts.getString("--size");
                bp = core::simulateBoardPanelEdit(rawText, edits);
            } else {
                bp = core::decodeBoardPanelCapture(rawText);
            }
            if (bp.action != "r84-s07-font-control" && bp.error == 0) {
                return r9EmitEnvelope(out, args[0], 3, -EINVAL,
                                      "Capture action mismatch for font-size: " + bp.action, {
                    {"subcommand", quote("font-size")},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            const int exitCode = (bp.error == 0) ? 0 : 3;
            return r9EmitEnvelope(out, args[0], exitCode, bp.error,
                                  bp.error == 0 ? std::string() : bp.detail, {
                {"subcommand", quote("font-size")},
                {"feature_id", quote(kFeatureIdD11)},
                {"domain", quote(kDomainD11)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"capture_action", quote(bp.action)},
                {"panel", quote(bp.panel)},
                {"detail", quote(bp.detail)},
                {"fields", jsonBoardPanelFields(bp.fields)}
            });
        }

        // Direct D11 JSON capture format
        std::string reqSize = opts.getString("--size");
        bool capClamp = clamp;
        int capInitial = static_cast<int>(initialPt);
        core::R84S07Mode capMode = mode;
        try {
            if (reqSize.empty() && root.has("point_size_text")) {
                reqSize = jsonToString(root.at("point_size_text"), "point_size_text");
            } else if (reqSize.empty() && root.has("size")) {
                const Json &sv = root.at("size");
                if (sv.kind != Json::String && sv.kind != Json::Number) {
                    throw std::invalid_argument("Expected string or number for size");
                }
                reqSize = sv.text;
            }
            if (!opts.hasValue("--initial-size") && root.has("initial_point_size")) {
                capInitial = static_cast<int>(jsonToInt64(root.at("initial_point_size"), "initial_point_size", 1, 256));
            }
            if (!opts.hasFlag("--clamp") && root.has("clamp")) {
                capClamp = jsonToBool(root.at("clamp"), "clamp");
            }
            if (!opts.hasValue("--mode") && root.has("mode")) {
                const std::string m = jsonToString(root.at("mode"), "mode");
                if (m == "replay") capMode = core::R84S07Mode::FaithfulElfReplay;
                else if (m == "safe") capMode = core::R84S07Mode::SafeHardwareMode;
                else throw std::invalid_argument("Invalid mode in capture: " + m);
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, args[0], 3, -EINVAL, ex.what(), {
                {"subcommand", quote("font-size")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        core::R84FontControlModel model(core::R84FontSpec(family, capInitial, 400, false, false),
                                        "QWidget { color: #eee; }");
        model.registerWidget(core::R84WidgetFontState("textBrowser",
            core::R84FontSpec("Courier 10 Pitch", capInitial, 400, false, true)));
        model.registerWidget(core::R84WidgetFontState("headerLabel",
            core::R84FontSpec("Noto Sans", capInitial, 700, false, false)));

        const core::R84FontApplyResult res = oldElfWitness
            ? model.applyFontSizeOldElfWitness(reqSize)
            : model.applyFontSize(reqSize, capMode, capClamp);
        const int exitCode = (res.error == 0) ? 0 : 3;
        return r9EmitEnvelope(out, args[0], exitCode, res.error,
                              res.error == 0 ? std::string() : res.feedback, {
            {"subcommand", quote("font-size")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(modeName(capMode))},
            {"old_elf_witness", boolean(oldElfWitness)},
            {"applied", boolean(res.applied)},
            {"clamped", boolean(res.clamped)},
            {"preserved_widget_families", boolean(res.preservedWidgetFamilies)},
            {"requested_point_size", number(static_cast<double>(res.requestedPointSize))},
            {"applied_point_size", number(static_cast<double>(res.appliedPointSize))},
            {"widgets_updated", number(static_cast<double>(res.widgetsUpdated))},
            {"stylesheet_refreshes", number(static_cast<double>(res.stylesheetRefreshes))},
            {"monospace_family", quote(model.widgets()[0].font.family)},
            {"feedback", quote(res.feedback)}
        });
    }

    core::R84FontControlModel model(
        core::R84FontSpec(family, static_cast<int>(initialPt), 400, false, false),
        "QWidget { color: #eee; }");
    model.registerWidget(core::R84WidgetFontState("textBrowser",
        core::R84FontSpec("Courier 10 Pitch", static_cast<int>(initialPt), 400, false, true)));
    model.registerWidget(core::R84WidgetFontState("headerLabel",
        core::R84FontSpec("Noto Sans", static_cast<int>(initialPt), 700, false, false)));

    if (!opts.hasValue("--size")) {
        return r9EmitEnvelope(out, args[0], 0, 0, "", {
            {"subcommand", quote("font-size")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(modeName(mode))},
            {"applied", boolean(false)},
            {"default_point_size", number(static_cast<double>(core::R84FontControlModel::kDefaultPointSize))},
            {"min_safe_point_size", number(static_cast<double>(core::R84FontControlModel::kMinSafePointSize))},
            {"max_safe_point_size", number(static_cast<double>(core::R84FontControlModel::kMaxSafePointSize))},
            {"current_point_size", number(static_cast<double>(model.appFont().pointSize))},
            {"apply_button_text", quote(model.applyButtonText())}
        });
    }

    const std::string reqSize = opts.getString("--size");
    const core::R84FontApplyResult res = oldElfWitness
        ? model.applyFontSizeOldElfWitness(reqSize)
        : model.applyFontSize(reqSize, mode, clamp);

    std::vector<std::string> widgetItems;
    for (std::size_t i = 0; i < model.widgets().size(); ++i) {
        const core::R84WidgetFontState &ws = model.widgets()[i];
        widgetItems.push_back(object({
            {"widget_id", quote(ws.widgetId)},
            {"family", quote(ws.font.family)},
            {"point_size", number(static_cast<double>(ws.font.pointSize))},
            {"weight", number(static_cast<double>(ws.font.weight))},
            {"monospace", boolean(ws.font.monospace)},
            {"geometry_updates", number(static_cast<double>(ws.geometryUpdates))},
            {"repaints", number(static_cast<double>(ws.repaints))}
        }));
    }

    const int exitCode = (res.error == 0) ? 0
        : ((res.error == -EINVAL || res.error == -ERANGE) ? 2 : 3);
    return r9EmitEnvelope(out, args[0], exitCode, res.error,
                          res.error == 0 ? std::string() : res.feedback, {
        {"subcommand", quote("font-size")},
        {"feature_id", quote(kFeatureIdD11)},
        {"domain", quote(kDomainD11)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"mode", quote(modeName(mode))},
        {"old_elf_witness", boolean(oldElfWitness)},
        {"applied", boolean(res.applied)},
        {"clamped", boolean(res.clamped)},
        {"preserved_widget_families", boolean(res.preservedWidgetFamilies)},
        {"requested_point_size", number(static_cast<double>(res.requestedPointSize))},
        {"applied_point_size", number(static_cast<double>(res.appliedPointSize))},
        {"widgets_updated", number(static_cast<double>(res.widgetsUpdated))},
        {"stylesheet_refreshes", number(static_cast<double>(res.stylesheetRefreshes))},
        {"feedback", quote(res.feedback)},
        {"widgets", array(widgetItems)}
    });
}

// ---------------------------------------------------------------------------
// Subcommand 2: plot-export (Chart/Callout/Plot_2/Plot_3/mwindow4..7)
// ---------------------------------------------------------------------------
std::string buildPlotCsv(const std::vector<std::vector<core::R84Point2D>> &curves,
                         const std::vector<std::string> &curveNames) {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << "curve,index,x,y\n";
    for (std::size_t c = 0; c < curves.size(); ++c) {
        const std::string cname = (c < curveNames.size() && !curveNames[c].empty())
            ? curveNames[c]
            : ("Curve" + std::to_string(c));
        for (std::size_t p = 0; p < curves[c].size(); ++p) {
            oss << cname << ',' << p << ','
                << std::setprecision(12) << curves[c][p].x << ','
                << std::setprecision(12) << curves[c][p].y << '\n';
        }
    }
    return oss.str();
}

int writeOutputFileText(const std::string &path,
                        const std::string &content,
                        std::string &errorOut) {
    if (path.empty() || path.find('\0') != std::string::npos) {
        errorOut = "Invalid --output file path";
        return -EINVAL;
    }
    std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!ofs) {
        errorOut = "Failed to open output file for writing: " + path;
        return -EIO;
    }
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
    if (!ofs) {
        errorOut = "Failed writing output file: " + path;
        return -EIO;
    }
    return 0;
}

int runPlotExport(const std::vector<std::string> &args, std::ostream &out) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {
        "--json", "--audit-teardown", "--include-inventory"
    };
    const std::vector<std::string> allowedKeys = {
        "--variant", "--points", "--title", "--x-label", "--y-label",
        "--format", "--width", "--height", "--wheel-delta", "--curve0-visible",
        "--mode", "--capture", "--output"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    core::R84S07Mode mode = core::R84S07Mode::SafeHardwareMode;
    if (!parseS07Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    std::string variant = opts.getString("--variant", "mwindow4");
    const std::string fmt = opts.getString("--format", "json");
    if (fmt != "json" && fmt != "csv") {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Invalid --format value (expected 'json' or 'csv'): " + fmt, {});
    }
    if (variant != "mwindow4" && variant != "mwindow5" && variant != "mwindow6" &&
        variant != "mwindow7" && variant != "chart" && variant != "plot-view" &&
        variant != "inventory") {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Invalid --variant value: " + variant, {});
    }

    double width = 1000.0;
    double height = 800.0;
    std::int64_t wheelDelta = 120;
    bool hasCurve0Vis = opts.hasValue("--curve0-visible");
    bool curve0Vis = true;
    if (!opts.getDouble("--width", width, parseErr, 10.0, 16384.0, false, 1000.0) ||
        !opts.getDouble("--height", height, parseErr, 10.0, 16384.0, false, 800.0) ||
        !opts.getInt64("--wheel-delta", wheelDelta, parseErr, -10000, 10000, false, 120) ||
        !opts.getBool("--curve0-visible", curve0Vis, parseErr, false, true)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    std::vector<std::vector<core::R84Point2D>> curves;
    if (opts.hasValue("--points")) {
        if (!parseCurvesSpec(opts.getString("--points"), curves, parseErr)) {
            return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
        }
    }

    std::string title = opts.getString("--title", variant);
    std::string xLabel = opts.getString("--x-label", "X");
    std::string yLabel = opts.getString("--y-label", "Y");
    std::vector<std::string> curveNames;

    if (opts.hasValue("--capture")) {
        std::string rawText;
        Json root;
        std::string capErr;
        int capRc = 0;
        if (!parseJsonFile(opts.getString("--capture"), rawText, root, capErr, capRc)) {
            return r9EmitEnvelope(out, args[0], 3, capRc, capErr, {
                {"subcommand", quote("plot-export")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        if (isBoardPanelCaptureObject(root)) {
            core::BoardPanelResult bp;
            if (hasCurve0Vis) {
                std::map<std::string, std::string> edits;
                edits["curve0_visible"] = curve0Vis ? "true" : "false";
                bp = core::simulateBoardPanelEdit(rawText, edits);
            } else {
                bp = core::decodeBoardPanelCapture(rawText);
            }
            if (bp.error == 0 &&
                bp.action != "r84-s07-plot-view" &&
                bp.action != "r84-s07-mwindow-curve") {
                return r9EmitEnvelope(out, args[0], 3, -EINVAL,
                                      "Capture action mismatch for plot-export: " + bp.action, {
                    {"subcommand", quote("plot-export")},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            const int exitCode = (bp.error == 0) ? 0 : 3;
            return r9EmitEnvelope(out, args[0], exitCode, bp.error,
                                  bp.error == 0 ? std::string() : bp.detail, {
                {"subcommand", quote("plot-export")},
                {"feature_id", quote(kFeatureIdD11)},
                {"domain", quote(kDomainD11)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"capture_action", quote(bp.action)},
                {"panel", quote(bp.panel)},
                {"detail", quote(bp.detail)},
                {"fields", jsonBoardPanelFields(bp.fields)}
            });
        }

        try {
            if (!opts.hasValue("--variant") && root.has("variant")) {
                variant = jsonToString(root.at("variant"), "variant");
                if (variant != "mwindow4" && variant != "mwindow5" && variant != "mwindow6" &&
                    variant != "mwindow7" && variant != "chart" && variant != "plot-view" &&
                    variant != "inventory") {
                    throw std::invalid_argument("Invalid variant in capture: " + variant);
                }
            }
            if (!opts.hasValue("--mode") && root.has("mode")) {
                const std::string m = jsonToString(root.at("mode"), "mode");
                if (m == "replay") mode = core::R84S07Mode::FaithfulElfReplay;
                else if (m == "safe") mode = core::R84S07Mode::SafeHardwareMode;
                else throw std::invalid_argument("Invalid mode in capture: " + m);
            }
            if (!opts.hasValue("--title") && root.has("title")) {
                title = jsonToString(root.at("title"), "title");
            }
            if (!opts.hasValue("--x-label") && root.has("x_label")) {
                xLabel = jsonToString(root.at("x_label"), "x_label");
            }
            if (!opts.hasValue("--y-label") && root.has("y_label")) {
                yLabel = jsonToString(root.at("y_label"), "y_label");
            }
            if (!opts.hasValue("--wheel-delta") && root.has("wheel_delta")) {
                wheelDelta = jsonToInt64(root.at("wheel_delta"), "wheel_delta", -10000, 10000);
            }
            if (root.has("curve_names")) {
                const Json &cn = root.at("curve_names");
                if (cn.kind != Json::Array) throw std::invalid_argument("Expected array for curve_names");
                for (std::size_t i = 0; i < cn.items.size(); ++i) {
                    curveNames.push_back(jsonToString(cn.items[i], "curve_names[]"));
                }
            }
            if (curves.empty() && root.has("curves")) {
                const Json &cs = root.at("curves");
                if (cs.kind != Json::Array || cs.items.empty()) {
                    throw std::invalid_argument("Expected non-empty curves array");
                }
                for (std::size_t c = 0; c < cs.items.size(); ++c) {
                    if (cs.items[c].kind != Json::Array || cs.items[c].items.empty()) {
                        throw std::invalid_argument("Expected non-empty curve point array");
                    }
                    std::vector<core::R84Point2D> pts;
                    for (std::size_t p = 0; p < cs.items[c].items.size(); ++p) {
                        const Json &pt = cs.items[c].items[p];
                        if (pt.kind != Json::Array || pt.items.size() != 2u) {
                            throw std::invalid_argument("Expected [x, y] point pair");
                        }
                        pts.push_back(core::R84Point2D(
                            jsonToDouble(pt.items[0], "x"),
                            jsonToDouble(pt.items[1], "y")));
                    }
                    curves.push_back(pts);
                }
            } else if (curves.empty() && root.has("points")) {
                const Json &ps = root.at("points");
                if (ps.kind != Json::Array || ps.items.empty()) {
                    throw std::invalid_argument("Expected non-empty points array");
                }
                std::vector<core::R84Point2D> pts;
                for (std::size_t p = 0; p < ps.items.size(); ++p) {
                    const Json &pt = ps.items[p];
                    if (pt.kind != Json::Array || pt.items.size() != 2u) {
                        throw std::invalid_argument("Expected [x, y] point pair");
                    }
                    pts.push_back(core::R84Point2D(
                        jsonToDouble(pt.items[0], "x"),
                        jsonToDouble(pt.items[1], "y")));
                }
                curves.push_back(pts);
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, args[0], 3, -EINVAL, ex.what(), {
                {"subcommand", quote("plot-export")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    if (curves.empty()) {
        std::vector<core::R84Point2D> defCurve;
        defCurve.push_back(core::R84Point2D(0.0, 1000.0));
        defCurve.push_back(core::R84Point2D(50.0, 1250.0));
        defCurve.push_back(core::R84Point2D(100.0, 1400.0));
        curves.push_back(defCurve);
    }

    std::vector<std::string> labels;
    labels.push_back(title);
    labels.push_back(xLabel);
    labels.push_back(yLabel);
    for (std::size_t c = 0; c < curves.size(); ++c) {
        if (c < curveNames.size() && !curveNames[c].empty()) {
            labels.push_back(curveNames[c]);
        } else {
            const std::string fallback = "Curve " + std::to_string(c);
            labels.push_back(fallback);
            if (curveNames.size() <= c) curveNames.push_back(fallback);
        }
    }

    Fields data = {
        {"subcommand", quote("plot-export")},
        {"feature_id", quote(kFeatureIdD11)},
        {"domain", quote(kDomainD11)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"variant", quote(variant)},
        {"format", quote(fmt)},
        {"mode", quote(modeName(mode))},
        {"curve_count", number(static_cast<double>(curves.size()))}
    };

    if (variant == "inventory") {
        data.push_back({"class_inventory_count",
                        number(static_cast<double>(core::r84S07ClassInventory().size()))});
        data.push_back({"class_inventory", jsonClassInventory()});
    } else if (variant == "plot-view") {
        core::R84Plot2Model plot2;
        plot2.view().onWheel(static_cast<int>(wheelDelta), mode);
        const core::R84PlotTeardownAudit p2Audit = plot2.auditTeardown(mode);

        core::R84Plot3Model plot3;
        const int rcRight = plot3.view().connectSignal(
            core::R84View2Signal::MouseReleasedRightButton,
            mode == core::R84S07Mode::SafeHardwareMode,
            mode);
        const core::R84PlotTeardownAudit p3Audit = plot3.auditTeardown(mode);

        core::R84GraphicsViewZoomModel zoom(width, height);
        zoom.onMouseMove(core::R84Point2D(width * 0.25, height * 0.25));
        const bool zoomed = zoom.onWheel(static_cast<int>(wheelDelta), true,
                                         core::R84GraphicsViewZoomModel::kControlModifier, mode);
        data.push_back({"plot2_scale_x", number(plot2.view().scaleX())});
        data.push_back({"plot2_scale_y", number(plot2.view().scaleY())});
        data.push_back({"plot2_teardown_audit", jsonPlotAuditObject(p2Audit)});
        data.push_back({"plot3_teardown_audit", jsonPlotAuditObject(p3Audit)});
        data.push_back({"view2_right_release_rc", number(static_cast<double>(rcRight))});
        data.push_back({"zoom_triggered", boolean(zoomed)});
        data.push_back({"zoom_scale", number(zoom.scale())});
    } else if (variant == "chart") {
        core::R84ChartModel chart;
        chart.setTitle(title);
        for (std::size_t c = 0; c < curves.size() && c < core::R84ChartModel::kGroupCount; ++c) {
            chart.group(c).s1.name = labels[3u + c];
            chart.group(c).s1.points = curves[c];
        }
        std::shared_ptr<int> seriesToken(new int(1));
        core::R84CalloutModel callout(chart.lifetimeToken(), seriesToken, 0u);
        callout.setText(core::formatMainWindow2Tooltip(
            core::R84TooltipKind::GenericXY, curves[0][0].x, curves[0][0].y));
        callout.setAnchor(curves[0][0]);
        callout.updateGeometry();
        const core::R84ChartTeardownAudit chartAudit = chart.auditTeardown(mode);
        const core::R84CalloutTeardownAudit calloutAudit = callout.destroyCallout(mode);

        data.push_back({"title", quote(chart.title())});
        data.push_back({"group_count", number(static_cast<double>(core::R84ChartModel::kGroupCount))});
        data.push_back({"chart_teardown_audit", object({
            {"leaked_axis2_count", number(static_cast<double>(chartAudit.leakedAxis2Count))},
            {"leaked_d2_count", number(static_cast<double>(chartAudit.leakedD2Count))},
            {"leaked_titles", boolean(chartAudit.leakedTitles)},
            {"all_owned_resources_freed", boolean(chartAudit.allOwnedResourcesFreed)}
        })});
        data.push_back({"callout_teardown_audit", object({
            {"chart_still_alive", boolean(calloutAudit.chartStillAlive)},
            {"series_still_alive", boolean(calloutAudit.seriesStillAlive)},
            {"uaf_avoided", boolean(calloutAudit.uafAvoided)},
            {"double_free_avoided", boolean(calloutAudit.doubleFreeAvoided)},
            {"legacy_would_destroy_chart", boolean(calloutAudit.legacyWouldDestroyChart)},
            {"legacy_would_destroy_series", boolean(calloutAudit.legacyWouldDestroySeries)}
        })});
    } else if (variant == "mwindow5") {
        core::R84MWindow5Model w5(curves, labels, false, mode);
        w5.onResize(width, height);
        w5.setMarkerDataPosition(0u, curves[0].back());
        const core::R84PlotTeardownAudit audit = w5.plot().auditTeardown(mode);
        data.push_back({"plot_width", number(w5.plotWidth())});
        data.push_back({"plot_height", number(w5.plotHeight())});
        data.push_back({"bounds", jsonBoundsObject(w5.bounds())});
        data.push_back({"marker0_scene", jsonPointObject(w5.markerScenePositions()[0])});
        data.push_back({"marker_count", number(static_cast<double>(core::R84MWindow5Model::kMarkerCount))});
        data.push_back({"teardown_audit", jsonPlotAuditObject(audit)});
    } else if (variant == "mwindow6") {
        core::R84MWindow6Model w6(curves, labels, mode);
        w6.onResize(width, height);
        w6.setMarkerDataPosition(curves[0].back());
        const core::R84PlotTeardownAudit audit = w6.plot().auditTeardown(mode);
        data.push_back({"bounds", jsonBoundsObject(w6.bounds())});
        data.push_back({"marker_scene", jsonPointObject(w6.markerScenePosition())});
        data.push_back({"teardown_audit", jsonPlotAuditObject(audit)});
    } else if (variant == "mwindow7") {
        core::R84MWindow7Model w7(curves, labels, "VF Editor", mode);
        const int resizeRc = w7.onResize(width, height);
        if (hasCurve0Vis) w7.checkboxClicked(0u, curve0Vis);
        const core::R84PlotTeardownAudit audit = w7.plot().auditTeardown(mode);
        std::vector<std::string> visArr;
        for (std::size_t i = 0; i < w7.curveVisible().size(); ++i) {
            visArr.push_back(boolean(w7.curveVisible()[i]));
        }
        std::vector<std::string> colArr;
        for (std::size_t i = 0; i < w7.curveColors().size(); ++i) {
            colArr.push_back(jsonColorObject(w7.curveColors()[i]));
        }
        data.push_back({"title", quote(w7.title())});
        data.push_back({"resize_rc", number(static_cast<double>(resizeRc))});
        data.push_back({"plot_width", number(w7.plotWidth())});
        data.push_back({"plot_height", number(w7.plotHeight())});
        data.push_back({"bounds", jsonBoundsObject(w7.bounds())});
        data.push_back({"curve_visible", array(visArr)});
        data.push_back({"curve_colors", array(colArr)});
        data.push_back({"right_release_connections",
                        number(static_cast<double>(w7.plot().view().connectionCount(
                            core::R84View2Signal::MouseReleasedRightButton)))});
        data.push_back({"teardown_audit", jsonPlotAuditObject(audit)});
    } else {
        // mwindow4 (default)
        core::R84MWindow4Model w4(curves, labels, mode);
        const core::R84PlotTeardownAudit audit = w4.plot().auditTeardown(mode);
        std::vector<std::string> xTickArr;
        std::vector<std::string> yTickArr;
        for (std::size_t i = 0; i < 5u; ++i) {
            xTickArr.push_back(number(w4.xTicks()[i]));
            yTickArr.push_back(number(w4.yTicks()[i]));
        }
        std::vector<std::string> colArr;
        std::size_t segTotal = 0;
        for (std::size_t c = 0; c < w4.curveColors().size(); ++c) {
            colArr.push_back(jsonColorObject(w4.curveColors()[c]));
            segTotal += w4.curveSegments()[c].size();
        }
        data.push_back({"title", quote(w4.title())});
        data.push_back({"x_label", quote(w4.xLabel())});
        data.push_back({"y_label", quote(w4.yLabel())});
        data.push_back({"plot_width", number(w4.plotWidth())});
        data.push_back({"plot_height", number(w4.plotHeight())});
        data.push_back({"bounds", jsonBoundsObject(w4.bounds())});
        data.push_back({"x_ticks", array(xTickArr)});
        data.push_back({"y_ticks", array(yTickArr)});
        data.push_back({"curve_names", jsonStringVector(w4.curveNames())});
        data.push_back({"curve_colors", array(colArr)});
        data.push_back({"segment_count", number(static_cast<double>(segTotal))});
        data.push_back({"teardown_audit", jsonPlotAuditObject(audit)});
    }

    const std::string csvText = buildPlotCsv(curves, curveNames);
    if (fmt == "csv") {
        data.push_back({"csv", quote(csvText)});
    } else if (variant != "inventory") {
        std::vector<std::string> curveJsonArr;
        for (std::size_t c = 0; c < curves.size(); ++c) {
            std::vector<std::string> ptArr;
            for (std::size_t p = 0; p < curves[c].size(); ++p) {
                ptArr.push_back(jsonPointObject(curves[c][p]));
            }
            curveJsonArr.push_back(object({
                {"name", quote(c < curveNames.size() ? curveNames[c] : ("Curve " + std::to_string(c)))},
                {"points", array(ptArr)}
            }));
        }
        data.push_back({"curves", array(curveJsonArr)});
    }

    if (opts.hasFlag("--include-inventory") && variant != "inventory") {
        data.push_back({"class_inventory_count",
                        number(static_cast<double>(core::r84S07ClassInventory().size()))});
        data.push_back({"class_inventory", jsonClassInventory()});
    }

    if (opts.hasFlag("--audit-teardown")) {
        data.push_back({"audit_requested", boolean(true)});
    }

    if (opts.hasValue("--output")) {
        const std::string outPath = opts.getString("--output");
        const std::string payload = (fmt == "csv") ? csvText : (object(data) + "\n");
        std::string writeErr;
        const int wrc = writeOutputFileText(outPath, payload, writeErr);
        if (wrc != 0) {
            return r9EmitEnvelope(out, args[0], 3, wrc, writeErr, {
                {"subcommand", quote("plot-export")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        data.push_back({"output_file", quote(outPath)});
        data.push_back({"output_bytes", number(static_cast<double>(payload.size()))});
    }

    return r9EmitEnvelope(out, args[0], 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// Subcommand 3: affinity-list (LinuxAffinityOps + makeLinuxProcessAffinityBackend)
// ---------------------------------------------------------------------------
int runAffinityList(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {"--json", "--include-affinity"};
    const std::vector<std::string> allowedKeys = {"--pid", "--name", "--limit", "--capture"};
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    const bool hasPid = opts.hasValue("--pid");
    std::uint64_t pidFilter64 = 0;
    std::uint64_t limit = 200u;
    if (!opts.getUInt64("--pid", pidFilter64, parseErr, 0x7fffffffu, false, 0u) ||
        (hasPid && pidFilter64 == 0u) ||
        !opts.getUInt64("--limit", limit, parseErr, 100000u, false, 200u)) {
        if (hasPid && pidFilter64 == 0u && parseErr.empty()) {
            parseErr = "--pid must be >= 1";
        }
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    const std::uint32_t pidFilter = static_cast<std::uint32_t>(pidFilter64);
    const std::string nameFilter = opts.getString("--name");
    const bool includeAffinity = opts.hasFlag("--include-affinity") || hasPid;

    if (opts.hasValue("--capture")) {
        std::string rawText;
        Json root;
        std::string capErr;
        int capRc = 0;
        if (!parseJsonFile(opts.getString("--capture"), rawText, root, capErr, capRc)) {
            return r9EmitEnvelope(out, args[0], 3, capRc, capErr, {
                {"subcommand", quote("affinity-list")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        std::vector<std::string> topoJson;
        unsigned onlineCount = 0;
        unsigned logicalCount = 0;
        std::vector<std::string> procJson;
        std::size_t totalProcs = 0;
        std::size_t matchedProcs = 0;

        try {
            if (root.has("topology")) {
                const Json &ta = root.at("topology");
                if (ta.kind != Json::Array) throw std::invalid_argument("Expected topology array");
                for (std::size_t i = 0; i < ta.items.size(); ++i) {
                    const Json &e = ta.items[i];
                    if (e.kind != Json::Object) throw std::invalid_argument("Expected topology entry object");
                    const unsigned cpu = static_cast<unsigned>(jsonToUInt64Flex(e.at("cpu"), "cpu", 1048575u));
                    const int pkg = e.has("package") ? static_cast<int>(jsonToInt64(e.at("package"), "package", -1, 65535)) : 0;
                    const int coreId = e.has("core") ? static_cast<int>(jsonToInt64(e.at("core"), "core", -1, 65535)) : static_cast<int>(cpu);
                    const bool online = e.has("online") ? jsonToBool(e.at("online"), "online") : true;
                    if (online) ++onlineCount;
                    if (cpu + 1u > logicalCount) logicalCount = cpu + 1u;
                    topoJson.push_back(object({
                        {"logical_cpu", number(static_cast<double>(cpu))},
                        {"physical_package_id", number(static_cast<double>(pkg))},
                        {"core_id", number(static_cast<double>(coreId))},
                        {"online", boolean(online)}
                    }));
                }
            }
            if (root.has("logical_cpus")) {
                const unsigned lc = static_cast<unsigned>(jsonToUInt64Flex(root.at("logical_cpus"), "logical_cpus", 1048576u));
                if (lc > logicalCount) logicalCount = lc;
                if (onlineCount == 0u) onlineCount = lc;
            }
            if (root.has("processes")) {
                const Json &pa = root.at("processes");
                if (pa.kind != Json::Array) throw std::invalid_argument("Expected processes array");
                totalProcs = pa.items.size();
                for (std::size_t i = 0; i < pa.items.size(); ++i) {
                    const Json &e = pa.items[i];
                    if (e.kind != Json::Object) throw std::invalid_argument("Expected process entry object");
                    const std::uint32_t pid = static_cast<std::uint32_t>(jsonToUInt64Flex(e.at("pid"), "pid", 0x7fffffffu));
                    const std::string pname = jsonToString(e.at("name"), "name");
                    if (hasPid && pid != pidFilter) continue;
                    if (!nameFilter.empty() && !processNameMatches(pname, nameFilter)) continue;
                    ++matchedProcs;
                    if (procJson.size() >= static_cast<std::size_t>(limit)) continue;

                    std::vector<unsigned> cpus;
                    if (e.has("cpus")) {
                        const Json &ca = e.at("cpus");
                        if (ca.kind != Json::Array) throw std::invalid_argument("Expected cpus array");
                        for (std::size_t k = 0; k < ca.items.size(); ++k) {
                            cpus.push_back(static_cast<unsigned>(jsonToUInt64Flex(ca.items[k], "cpus[]", 1048575u)));
                        }
                    }
                    Fields pf = {
                        {"pid", number(static_cast<double>(pid))},
                        {"name", quote(pname)}
                    };
                    if (includeAffinity || e.has("cpus")) {
                        pf.push_back({"affinity_cpus", jsonUintVector(cpus)});
                    }
                    procJson.push_back(object(pf));
                }
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, args[0], 3, -EINVAL, ex.what(), {
                {"subcommand", quote("affinity-list")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        if (hasPid && matchedProcs == 0u) {
            return r9EmitEnvelope(out, args[0], 3, -ESRCH,
                                  "Process not found in capture: PID " + std::to_string(pidFilter), {
                {"subcommand", quote("affinity-list")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        return r9EmitEnvelope(out, args[0], 0, 0, "", {
            {"subcommand", quote("affinity-list")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"logical_cpu_count", number(static_cast<double>(logicalCount))},
            {"online_cpu_count", number(static_cast<double>(onlineCount))},
            {"total_processes", number(static_cast<double>(totalProcs))},
            {"matched_processes", number(static_cast<double>(matchedProcs))},
            {"topology", array(topoJson)},
            {"processes", array(procJson)}
        });
    }

    // Live OS device query (uses attachLinuxR9Devices without calling BackendFactory).
    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    hw.attachOsDevicesOnly(bundle);

#ifdef __linux__
    std::vector<platform::LinuxCpuTopologyEntry> topo;
    const int topoRc = platform::LinuxAffinityOps::queryOnlineTopology(topo);
    std::vector<std::string> topoJson;
    unsigned onlineCount = 0;
    unsigned logicalCount = 0;
    if (topoRc == 0) {
        topoJson.reserve(topo.size());
        for (std::size_t i = 0; i < topo.size(); ++i) {
            if (topo[i].online) ++onlineCount;
            if (topo[i].logicalCpu + 1u > logicalCount) logicalCount = topo[i].logicalCpu + 1u;
            topoJson.push_back(object({
                {"logical_cpu", number(static_cast<double>(topo[i].logicalCpu))},
                {"physical_package_id", number(static_cast<double>(topo[i].physicalPackageId))},
                {"core_id", number(static_cast<double>(topo[i].coreId))},
                {"online", boolean(topo[i].online)}
            }));
        }
    }

    std::shared_ptr<core::R84ProcessAffinityBackend> backend = bundle.affinityBackend;
    if (!backend) {
        backend = platform::makeLinuxProcessAffinityBackend();
    }

    std::vector<core::R84ProcessEntry> procs;
    const int listRc = backend->listProcesses(procs);
    if (listRc != 0) {
        return r9EmitEnvelope(out, args[0], 3, listRc,
                              "Failed to list Linux processes: " + r9ErrnoMessage(listRc), {
            {"subcommand", quote("affinity-list")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }

    std::vector<std::string> procJson;
    std::size_t matchedProcs = 0;
    for (std::size_t i = 0; i < procs.size(); ++i) {
        if (hasPid && procs[i].pid != pidFilter) continue;
        if (!nameFilter.empty() && !processNameMatches(procs[i].name, nameFilter)) continue;
        ++matchedProcs;
        if (procJson.size() >= static_cast<std::size_t>(limit)) continue;

        Fields pf = {
            {"pid", number(static_cast<double>(procs[i].pid))},
            {"name", quote(procs[i].name)}
        };
        if (includeAffinity) {
            std::vector<unsigned> cpus;
            const int affRc = platform::LinuxAffinityOps::getProcessAffinity(procs[i].pid, cpus);
            pf.push_back({"affinity_error", number(static_cast<double>(affRc))});
            pf.push_back({"affinity_cpus", jsonUintVector(cpus)});
        }
        procJson.push_back(object(pf));
    }

    if (hasPid && matchedProcs == 0u) {
        std::vector<unsigned> cpus;
        const int affRc = platform::LinuxAffinityOps::getProcessAffinity(pidFilter, cpus);
        if (affRc != 0) {
            return r9EmitEnvelope(out, args[0], 3, affRc,
                                  "Failed to query affinity for PID " + std::to_string(pidFilter) +
                                      ": " + r9ErrnoMessage(affRc), {
                {"subcommand", quote("affinity-list")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        matchedProcs = 1u;
        procJson.push_back(object({
            {"pid", number(static_cast<double>(pidFilter))},
            {"name", quote("")},
            {"affinity_error", number(0.0)},
            {"affinity_cpus", jsonUintVector(cpus)}
        }));
    }

    return r9EmitEnvelope(out, args[0], 0, 0, "", {
        {"subcommand", quote("affinity-list")},
        {"feature_id", quote(kFeatureIdD11)},
        {"domain", quote(kDomainD11)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(false)},
        {"os_device_accessed", boolean(true)},
        {"topology_error", number(static_cast<double>(topoRc))},
        {"logical_cpu_count", number(static_cast<double>(logicalCount))},
        {"online_cpu_count", number(static_cast<double>(onlineCount))},
        {"total_processes", number(static_cast<double>(procs.size()))},
        {"matched_processes", number(static_cast<double>(matchedProcs))},
        {"topology", array(topoJson)},
        {"processes", array(procJson)}
    });
#else
    return r9EmitEnvelope(out, args[0], 3, -EOPNOTSUPP,
                          "Live Linux affinity-list requires Linux /proc and sched_getaffinity (use --capture FILE offline)", {
        {"subcommand", quote("affinity-list")},
        {"feature_id", quote(kFeatureIdD11)},
        {"domain", quote(kDomainD11)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(false)}
    });
#endif
}

// ---------------------------------------------------------------------------
// Subcommand 4: affinity-apply (REQUIRES --apply!)
// ---------------------------------------------------------------------------
int runAffinityApply(const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {"--json", "--apply", "--dump"};
    const std::vector<std::string> allowedKeys = {
        "--pid", "--process", "--threads", "--hotkey", "--alt-e", "--alt-f",
        "--exempt", "--logical-cpus", "--mode", "--capture"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    // Strict write safety gate BEFORE any file/OS/hardware access!
    std::string applyErr;
    if (r9RequireApplyFlag(opts, "r9-ui-util affinity-apply", applyErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, applyErr, {
            {"subcommand", quote("affinity-apply")},
            {"requires_apply", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    core::R84S07Mode mode = core::R84S07Mode::SafeHardwareMode;
    if (!parseS07Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    const bool hasPid = opts.hasValue("--pid");
    const bool isDump = opts.hasFlag("--dump");
    const bool hasProcess = opts.hasValue("--process");
    const bool hasHotkey = opts.hasValue("--hotkey");

    std::uint64_t pid64 = 0;
    std::uint64_t logicalCpusOpt = 0;
    if (!opts.getUInt64("--pid", pid64, parseErr, 0x7fffffffu, false, 0u) ||
        (hasPid && pid64 == 0u) ||
        !opts.getUInt64("--logical-cpus", logicalCpusOpt, parseErr, 1048576u, false, 0u) ||
        (opts.hasValue("--logical-cpus") && logicalCpusOpt == 0u)) {
        if (parseErr.empty()) parseErr = "Invalid --pid or --logical-cpus value";
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    int hotkeyWparam = 5; // Default ALT+E when --process + --threads
    if (hasHotkey && !parseAltHotkeyWparam(opts.getString("--hotkey"), hotkeyWparam, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    const int modeCount = (hasPid ? 1 : 0) + (isDump ? 1 : 0) + (hasProcess ? 1 : 0);
    if (modeCount != 1) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Specify exactly one target mode: --pid PID, --dump, or --process NAME", {});
    }
    if (hasPid && (hasHotkey || opts.hasValue("--exempt"))) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "--pid cannot be combined with --hotkey or --exempt", {});
    }
    if (isDump && hasHotkey) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "--dump cannot be combined with --hotkey", {});
    }

    const std::string threadsRaw = normalizeThreadDelimiters(opts.getString("--threads"));
    const std::string altERaw = opts.hasValue("--alt-e")
        ? normalizeThreadDelimiters(opts.getString("--alt-e"))
        : threadsRaw;
    const std::string altFRaw = opts.hasValue("--alt-f")
        ? normalizeThreadDelimiters(opts.getString("--alt-f"))
        : threadsRaw;

    if ((hasPid || isDump) && threadsRaw.empty()) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Missing required option: --threads", {});
    }
    if (hasProcess) {
        if (hotkeyWparam == 5 && altERaw.empty()) {
            return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                                  "Process affinity (ALT+E) requires --threads or --alt-e", {});
        }
        if (hotkeyWparam == 6 && altFRaw.empty()) {
            return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                                  "Process affinity (ALT+F) requires --threads or --alt-f", {});
        }
    }

    // Offline capture execution using CaptureAffinityBackend
    if (opts.hasValue("--capture")) {
        std::string rawText;
        Json root;
        std::string capErr;
        int capRc = 0;
        if (!parseJsonFile(opts.getString("--capture"), rawText, root, capErr, capRc)) {
            return r9EmitEnvelope(out, args[0], 3, capRc, capErr, {
                {"subcommand", quote("affinity-apply")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        CaptureAffinityBackend mockBackend;
        unsigned logicalCpus = static_cast<unsigned>(logicalCpusOpt);
        try {
            if (logicalCpus == 0u && root.has("logical_cpus")) {
                logicalCpus = static_cast<unsigned>(jsonToUInt64Flex(root.at("logical_cpus"), "logical_cpus", 1048576u));
            }
            if (logicalCpus == 0u && root.has("topology") && root.at("topology").kind == Json::Array) {
                logicalCpus = static_cast<unsigned>(root.at("topology").items.size());
            }
            if (logicalCpus == 0u) logicalCpus = 16u;

            if (root.has("processes")) {
                const Json &pa = root.at("processes");
                if (pa.kind != Json::Array) throw std::invalid_argument("Expected processes array");
                for (std::size_t i = 0; i < pa.items.size(); ++i) {
                    const Json &e = pa.items[i];
                    if (e.kind != Json::Object) throw std::invalid_argument("Expected process entry object");
                    const std::uint32_t p = static_cast<std::uint32_t>(jsonToUInt64Flex(e.at("pid"), "pid", 0x7fffffffu));
                    const std::string n = jsonToString(e.at("name"), "name");
                    mockBackend.addProcess(p, n);
                }
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, args[0], 3, -EINVAL, ex.what(), {
                {"subcommand", quote("affinity-apply")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        if (hasPid) {
            const core::R84ThreadParseResult parsed = core::parseThreadIdList(threadsRaw, logicalCpus);
            if (parsed.error != 0) {
                const int code = (parsed.error == -EINVAL || parsed.error == -ERANGE) ? 2 : 3;
                return r9EmitEnvelope(out, args[0], code, parsed.error, parsed.detail, {
                    {"subcommand", quote("affinity-apply")},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)},
                    {"legacy_oob_overread_avoided", boolean(parsed.legacyOobOverReadAvoided)}
                });
            }
            const std::uint32_t pid = static_cast<std::uint32_t>(pid64);
            const int rc = mockBackend.setProcessAffinity(pid, parsed.mask);
            return r9EmitEnvelope(out, args[0], rc == 0 ? 0 : 3, rc,
                                  rc == 0 ? std::string() : r9ErrnoMessage(rc), {
                {"subcommand", quote("affinity-apply")},
                {"feature_id", quote(kFeatureIdD11)},
                {"domain", quote(kDomainD11)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"mode", quote(modeName(mode))},
                {"operation", quote("pid")},
                {"logical_cpu_count", number(static_cast<double>(logicalCpus))},
                {"parsed_cpu_ids", jsonUintVector(parsed.mask.cpuIds)},
                {"mask_words_hex", jsonMaskWordsHex(parsed.mask.maskWords)},
                {"legacy_oob_overread_avoided", boolean(parsed.legacyOobOverReadAvoided)},
                {"matched_processes", number(rc == 0 ? 1.0 : 0.0)},
                {"skipped_processes", number(0.0)},
                {"updated_pids", jsonUint32Vector(mockBackend.updatedPids())}
            });
        }

        core::R84AffinitySession session(logicalCpus, false, std::unique_ptr<core::R84AmdMmioClock>(), mode);
        core::R84AffinityApplyResult res;
        std::string opName;
        if (isDump) {
            opName = "dump";
            res = session.applyDumpAffinity(threadsRaw, opts.getString("--exempt"), &mockBackend);
        } else {
            opName = "process_hotkey";
            res = session.runAltHotkeyAffinity(
                hotkeyWparam, opts.getString("--process"), altERaw, altFRaw, &mockBackend);
        }
        session.closeSession();

        const int exitCode = (res.error == 0) ? 0
            : ((res.error == -EINVAL || res.error == -ERANGE) ? 2 : 3);
        return r9EmitEnvelope(out, args[0], exitCode, res.error,
                              res.error == 0 ? std::string() : res.detail, {
            {"subcommand", quote("affinity-apply")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(modeName(mode))},
            {"operation", quote(opName)},
            {"logical_cpu_count", number(static_cast<double>(logicalCpus))},
            {"matched_processes", number(static_cast<double>(res.matchedProcesses))},
            {"skipped_processes", number(static_cast<double>(res.skippedProcesses))},
            {"legacy_linux_noop_stub", boolean(res.legacyLinuxNoOpStub)},
            {"updated_pids", jsonUint32Vector(res.updatedPids)},
            {"detail", quote(res.detail)}
        });
    }

    // Live OS affinity apply via attachLinuxR9Devices / LinuxAffinityOps (no kmod BackendFactory open).
    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    hw.attachOsDevicesOnly(bundle);

#ifdef __linux__
    const unsigned logicalCpus = (logicalCpusOpt > 0u)
        ? static_cast<unsigned>(logicalCpusOpt)
        : resolveLinuxLogicalCpuCount();

    if (hasPid) {
        const core::R84ThreadParseResult parsed = core::parseThreadIdList(threadsRaw, logicalCpus);
        if (parsed.error != 0) {
            const int code = (parsed.error == -EINVAL || parsed.error == -ERANGE) ? 2 : 3;
            return r9EmitEnvelope(out, args[0], code, parsed.error, parsed.detail, {
                {"subcommand", quote("affinity-apply")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)},
                {"legacy_oob_overread_avoided", boolean(parsed.legacyOobOverReadAvoided)}
            });
        }
        const std::uint32_t pid = static_cast<std::uint32_t>(pid64);
        const int rc = platform::LinuxAffinityOps::setProcessAffinity(pid, parsed.mask.cpuIds);
        std::vector<std::uint32_t> updated;
        if (rc == 0) updated.push_back(pid);
        return r9EmitEnvelope(out, args[0], rc == 0 ? 0 : 3, rc,
                              rc == 0 ? std::string() : r9ErrnoMessage(rc), {
            {"subcommand", quote("affinity-apply")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)},
            {"os_device_accessed", boolean(true)},
            {"mode", quote(modeName(mode))},
            {"operation", quote("pid")},
            {"logical_cpu_count", number(static_cast<double>(logicalCpus))},
            {"parsed_cpu_ids", jsonUintVector(parsed.mask.cpuIds)},
            {"mask_words_hex", jsonMaskWordsHex(parsed.mask.maskWords)},
            {"legacy_oob_overread_avoided", boolean(parsed.legacyOobOverReadAvoided)},
            {"matched_processes", number(rc == 0 ? 1.0 : 0.0)},
            {"updated_pids", jsonUint32Vector(updated)}
        });
    }

    std::shared_ptr<core::R84ProcessAffinityBackend> backend = bundle.affinityBackend;
    if (!backend) {
        backend = platform::makeLinuxProcessAffinityBackend();
    }

    core::R84AffinitySession session(logicalCpus, false, std::unique_ptr<core::R84AmdMmioClock>(), mode);
    core::R84AffinityApplyResult res;
    std::string opName;
    if (isDump) {
        opName = "dump";
        res = session.applyDumpAffinity(threadsRaw, opts.getString("--exempt"), backend.get());
    } else {
        opName = "process_hotkey";
        res = session.runAltHotkeyAffinity(
            hotkeyWparam, opts.getString("--process"), altERaw, altFRaw, backend.get());
    }
    session.closeSession();

    const int exitCode = (res.error == 0) ? 0
        : ((res.error == -EINVAL || res.error == -ERANGE) ? 2 : 3);
    return r9EmitEnvelope(out, args[0], exitCode, res.error,
                          res.error == 0 ? std::string() : res.detail, {
        {"subcommand", quote("affinity-apply")},
        {"feature_id", quote(kFeatureIdD11)},
        {"domain", quote(kDomainD11)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(false)},
        {"os_device_accessed", boolean(true)},
        {"mode", quote(modeName(mode))},
        {"operation", quote(opName)},
        {"logical_cpu_count", number(static_cast<double>(logicalCpus))},
        {"matched_processes", number(static_cast<double>(res.matchedProcesses))},
        {"skipped_processes", number(static_cast<double>(res.skippedProcesses))},
        {"legacy_linux_noop_stub", boolean(res.legacyLinuxNoOpStub)},
        {"updated_pids", jsonUint32Vector(res.updatedPids)},
        {"detail", quote(res.detail)}
    });
#else
    return r9EmitEnvelope(out, args[0], 3, -EOPNOTSUPP,
                          "Live Linux affinity-apply requires Linux sched_setaffinity (use --capture FILE offline)", {
        {"subcommand", quote("affinity-apply")},
        {"feature_id", quote(kFeatureIdD11)},
        {"domain", quote(kDomainD11)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(false)}
    });
#endif
}

// ---------------------------------------------------------------------------
// Subcommand 5: affinity-oc (REQUIRES --apply! R84AffinityThread2Model)
// ---------------------------------------------------------------------------
int runAffinityOc(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {
        "--json", "--apply", "--tr5-es", "--no-vrm", "--no-bclk", "--has-spr-pci-bdf"
    };
    const std::vector<std::string> allowedKeys = {
        "--platform", "--profile", "--ratio", "--vcore-mv", "--bclk-mhz",
        "--current-ratio", "--current-vcore-mv", "--eclk-mode", "--cpus",
        "--spr-pci-bus", "--spr-pci-device", "--spr-pci-function",
        "--max-spr-polls", "--mode", "--capture"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    // Strict write safety gate BEFORE any file/hardware access!
    std::string applyErr;
    if (r9RequireApplyFlag(opts, "r9-ui-util affinity-oc", applyErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, applyErr, {
            {"subcommand", quote("affinity-oc")},
            {"requires_apply", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    core::R84S07Mode mode = core::R84S07Mode::SafeHardwareMode;
    if (!parseS07Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    core::R84AffinityPlatform platform = core::R84AffinityPlatform::IntelAdlRpl;
    if (opts.hasValue("--platform") &&
        !parseAffinityPlatform(opts.getString("--platform"), platform, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    int wparam = 7;
    if (opts.hasValue("--profile") &&
        !parseOcProfileWparam(opts.getString("--profile"), wparam, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    double ratioVal = 0.0;
    std::int64_t vcoreMv = 0;
    double bclkMhz = 0.0;
    std::int64_t currentRatio = 40;
    std::int64_t currentVcoreMv = 1200;
    std::int64_t eclkMode = 0;
    std::uint64_t sprBus = 0;
    std::uint64_t sprDev = 0;
    std::uint64_t sprFn = 0;
    std::uint64_t maxSprPolls = core::R84AffinityThread2Model::kDefaultMaxSprMailboxPolls;

    if (!opts.getDouble("--ratio", ratioVal, parseErr, 1.0, 200.0, false, 0.0) ||
        !opts.getInt64("--vcore-mv", vcoreMv, parseErr, 1, 5000, false, 0) ||
        !opts.getDouble("--bclk-mhz", bclkMhz, parseErr, 1.0, 1000.0, false, 0.0) ||
        !opts.getInt64("--current-ratio", currentRatio, parseErr, 1, 200, false, 40) ||
        !opts.getInt64("--current-vcore-mv", currentVcoreMv, parseErr, 1, 5000, false, 1200) ||
        !opts.getInt64("--eclk-mode", eclkMode, parseErr, 0, 10, false, 0) ||
        !opts.getUInt64("--spr-pci-bus", sprBus, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--spr-pci-device", sprDev, parseErr, 31u, false, 0u) ||
        !opts.getUInt64("--spr-pci-function", sprFn, parseErr, 7u, false, 0u) ||
        !opts.getUInt64("--max-spr-polls", maxSprPolls, parseErr, 100000u, false,
                        core::R84AffinityThread2Model::kDefaultMaxSprMailboxPolls)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (maxSprPolls == 0u) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, "--max-spr-polls must be >= 1", {});
    }

    std::vector<unsigned> cpus;
    if (opts.hasValue("--cpus") && !parseCpuIdList(opts.getString("--cpus"), cpus, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    const bool hasRatio = opts.hasValue("--ratio");
    const bool hasVcore = opts.hasValue("--vcore-mv");
    const bool hasBclk = opts.hasValue("--bclk-mhz");

    if (!opts.hasValue("--capture") && !hasRatio && !hasVcore && !hasBclk) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Specify at least one OC target: --ratio, --vcore-mv, or --bclk-mhz", {});
    }

    if (opts.hasValue("--capture")) {
        std::string rawText;
        Json root;
        std::string capErr;
        int capRc = 0;
        if (!parseJsonFile(opts.getString("--capture"), rawText, root, capErr, capRc)) {
            return r9EmitEnvelope(out, args[0], 3, capRc, capErr, {
                {"subcommand", quote("affinity-oc")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        if (isBoardPanelCaptureObject(root)) {
            core::BoardPanelResult bp;
            std::map<std::string, std::string> edits;
            if (hasRatio) edits["ratio"] = std::to_string(static_cast<int>(std::floor(ratioVal)));
            if (hasVcore) edits["vcore_mv"] = std::to_string(static_cast<long long>(vcoreMv));
            if (!edits.empty()) {
                bp = core::simulateBoardPanelEdit(rawText, edits);
            } else {
                bp = core::decodeBoardPanelCapture(rawText);
            }
            if (bp.error == 0 && bp.action != "r84-s07-affinity-oc") {
                return r9EmitEnvelope(out, args[0], 3, -EINVAL,
                                      "Capture action mismatch for affinity-oc: " + bp.action, {
                    {"subcommand", quote("affinity-oc")},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            const int exitCode = (bp.error == 0) ? 0 : 3;
            return r9EmitEnvelope(out, args[0], exitCode, bp.error,
                                  bp.error == 0 ? std::string() : bp.detail, {
                {"subcommand", quote("affinity-oc")},
                {"feature_id", quote(kFeatureIdD11)},
                {"domain", quote(kDomainD11)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"capture_action", quote(bp.action)},
                {"panel", quote(bp.panel)},
                {"detail", quote(bp.detail)},
                {"fields", jsonBoardPanelFields(bp.fields)}
            });
        }

        core::R84OcProfileRequest req;
        req.wparam = wparam;
        req.hasRatio = hasRatio;
        req.ratio = ratioVal;
        req.hasVcore = hasVcore;
        req.vcoreMv = static_cast<int>(vcoreMv);
        req.hasBclk = hasBclk;
        req.bclkMhz = bclkMhz;

        core::R84AffinityThread2Model::HardwareContext ctx;
        ctx.platform = platform;
        ctx.isTr5Es = opts.hasFlag("--tr5-es");
        ctx.eclkMode = static_cast<int>(eclkMode);
        ctx.vrmAvailable = !opts.hasFlag("--no-vrm");
        ctx.bclkAvailable = !opts.hasFlag("--no-bclk");
        ctx.currentRatio = static_cast<int>(currentRatio);
        ctx.currentVcoreMv = static_cast<int>(currentVcoreMv);
        ctx.physicalCoreLogicalIds = cpus;

        try {
            if (!opts.hasValue("--platform") && root.has("platform")) {
                std::string pErr;
                if (!parseAffinityPlatform(jsonToString(root.at("platform"), "platform"), ctx.platform, pErr)) {
                    throw std::invalid_argument(pErr);
                }
            }
            if (!opts.hasValue("--profile") && root.has("wparam")) {
                req.wparam = static_cast<int>(jsonToInt64(root.at("wparam"), "wparam", 7, 9));
            }
            if (!req.hasRatio && root.has("ratio")) {
                req.hasRatio = true;
                req.ratio = jsonToDouble(root.at("ratio"), "ratio");
            }
            if (!req.hasVcore && root.has("vcore_mv")) {
                req.hasVcore = true;
                req.vcoreMv = static_cast<int>(jsonToInt64(root.at("vcore_mv"), "vcore_mv", 1, 5000));
            }
            if (!req.hasBclk && root.has("bclk_mhz")) {
                req.hasBclk = true;
                req.bclkMhz = jsonToDouble(root.at("bclk_mhz"), "bclk_mhz");
            }
            if (!opts.hasValue("--current-ratio") && root.has("current_ratio")) {
                ctx.currentRatio = static_cast<int>(jsonToInt64(root.at("current_ratio"), "current_ratio", 1, 200));
            }
            if (!opts.hasValue("--current-vcore-mv") && root.has("current_vcore_mv")) {
                ctx.currentVcoreMv = static_cast<int>(jsonToInt64(root.at("current_vcore_mv"), "current_vcore_mv", 1, 5000));
            }
            if (!opts.hasFlag("--tr5-es") && root.has("is_tr5_es")) {
                ctx.isTr5Es = jsonToBool(root.at("is_tr5_es"), "is_tr5_es");
            }
            if (!opts.hasValue("--eclk-mode") && root.has("eclk_mode")) {
                ctx.eclkMode = static_cast<int>(jsonToInt64(root.at("eclk_mode"), "eclk_mode", 0, 10));
            }
            if (!opts.hasFlag("--no-vrm") && root.has("vrm_available")) {
                ctx.vrmAvailable = jsonToBool(root.at("vrm_available"), "vrm_available");
            }
            if (!opts.hasFlag("--no-bclk") && root.has("bclk_available")) {
                ctx.bclkAvailable = jsonToBool(root.at("bclk_available"), "bclk_available");
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, args[0], 3, -EINVAL, ex.what(), {
                {"subcommand", quote("affinity-oc")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        const core::R84OcProfileResult res = core::R84AffinityThread2Model::executeSync(req, ctx, mode);
        const int exitCode = (res.error == 0) ? 0 : 3;
        return r9EmitEnvelope(out, args[0], exitCode, res.error,
                              res.error == 0 ? std::string() : res.detail, {
            {"subcommand", quote("affinity-oc")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(modeName(mode))},
            {"platform", quote(platformName(ctx.platform))},
            {"wparam", number(static_cast<double>(req.wparam))},
            {"applied_ratio", number(static_cast<double>(res.appliedRatio))},
            {"applied_ratio_exact", number(res.appliedRatioExact)},
            {"applied_freq_mhz", number(static_cast<double>(res.appliedFreqMhz))},
            {"applied_vcore_mv", number(static_cast<double>(res.appliedVcoreMv))},
            {"applied_bclk_mhz", number(res.appliedBclkMhz)},
            {"max_safe_vcore_mv", number(static_cast<double>(core::R84AffinityThread2Model::kMaxSafeVcoreMv))},
            {"vcore_clamped", boolean(res.vcoreClamped)},
            {"vcore_before_ratio", boolean(res.vcoreBeforeRatio)},
            {"tr5_null_guard_triggered", boolean(res.tr5NullGuardTriggered)},
            {"op_trace", jsonStringVector(res.opTrace)},
            {"detail", quote(res.detail)}
        });
    }

    // Live hardware OC path via R9CliLazyHardware
    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int openRc = hw.acquire(bundle, &hwErr);
    if (openRc != 0 || !bundle.hasLowLevel()) {
        const int err = (openRc != 0) ? openRc : -ENODEV;
        return r9EmitEnvelope(out, args[0], 3, err,
                              hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
            {"subcommand", quote("affinity-oc")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }

    if (platform == core::R84AffinityPlatform::IntelAdlRpl ||
        platform == core::R84AffinityPlatform::IntelSpr) {
        std::string cpuVendor;
        const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
        if (intelRc != 0) {
            const std::string msg =
                "Intel-only command refused on non-Intel host" +
                (cpuVendor.empty() ? std::string() : (" (" + cpuVendor + ")"));
            return r9EmitEnvelope(out, args[0], 3, intelRc, msg, {
                {"subcommand", quote("affinity-oc")},
                {"feature_id", quote(kFeatureIdD11)},
                {"domain", quote(kDomainD11)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)},
                {"platform", quote(platformName(platform))},
                {"cpu_vendor", quote(cpuVendor)}
            });
        }
    }

    core::R84OcProfileRequest req;
    req.wparam = wparam;
    req.hasRatio = hasRatio;
    req.ratio = ratioVal;
    req.hasVcore = hasVcore;
    req.vcoreMv = static_cast<int>(vcoreMv);
    req.hasBclk = hasBclk;
    req.bclkMhz = bclkMhz;

    core::R84AffinityThread2Model::HardwareContext ctx;
    ctx.platform = platform;
    ctx.isTr5Es = opts.hasFlag("--tr5-es");
    ctx.eclkMode = static_cast<int>(eclkMode);
    ctx.vrmAvailable = !opts.hasFlag("--no-vrm");
    ctx.bclkAvailable = !opts.hasFlag("--no-bclk");
    ctx.currentRatio = static_cast<int>(currentRatio);
    ctx.currentVcoreMv = static_cast<int>(currentVcoreMv);
    ctx.hasSprPciBdf = opts.hasFlag("--has-spr-pci-bdf") ||
                       opts.hasValue("--spr-pci-bus") ||
                       opts.hasValue("--spr-pci-device") ||
                       opts.hasValue("--spr-pci-function");
    ctx.sprPciBus = static_cast<unsigned>(sprBus);
    ctx.sprPciDevice = static_cast<unsigned>(sprDev);
    ctx.sprPciFunction = static_cast<unsigned>(sprFn);
    ctx.maxSprMailboxPolls = static_cast<unsigned>(maxSprPolls);
    ctx.sprMailboxPollDelayUs = 10u;
    ctx.physicalCoreLogicalIds = cpus;
    ctx.bus = bundle.lowLevel.get();

    const core::R84OcProfileResult res = core::R84AffinityThread2Model::executeSync(req, ctx, mode);
    const int exitCode = (res.error == 0) ? 0 : 3;
    return r9EmitEnvelope(out, args[0], exitCode, res.error,
                          res.error == 0 ? std::string() : res.detail, {
        {"subcommand", quote("affinity-oc")},
        {"feature_id", quote(kFeatureIdD11)},
        {"domain", quote(kDomainD11)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"mode", quote(modeName(mode))},
        {"platform", quote(platformName(ctx.platform))},
        {"wparam", number(static_cast<double>(req.wparam))},
        {"applied_ratio", number(static_cast<double>(res.appliedRatio))},
        {"applied_ratio_exact", number(res.appliedRatioExact)},
        {"applied_freq_mhz", number(static_cast<double>(res.appliedFreqMhz))},
        {"applied_vcore_mv", number(static_cast<double>(res.appliedVcoreMv))},
        {"applied_bclk_mhz", number(res.appliedBclkMhz)},
        {"max_safe_vcore_mv", number(static_cast<double>(core::R84AffinityThread2Model::kMaxSafeVcoreMv))},
        {"vcore_clamped", boolean(res.vcoreClamped)},
        {"vcore_before_ratio", boolean(res.vcoreBeforeRatio)},
        {"tr5_null_guard_triggered", boolean(res.tr5NullGuardTriggered)},
        {"op_trace", jsonStringVector(res.opTrace)},
        {"detail", quote(res.detail)}
    });
}

// ---------------------------------------------------------------------------
// Subcommand 6: pf-monitor (mainwindow2 Mode 1 / PF Monitor & Cores Scaling)
// ---------------------------------------------------------------------------
int runPfMonitor(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {
        "--json", "--use-sio-vcore-23b", "--use-sio-vcore-23c", "--live-msr", "--probe-vrm"
    };
    const std::vector<std::string> allowedKeys = {
        "--vrm-code", "--vrm-voltage", "--vrm-voltage-mv", "--vrm-power", "--vrm-temp",
        "--sio-vcore", "--sio-vcore-mv",
        "--avg-freq", "--slowest-freq", "--fastest-freq", "--avg-temp", "--hottest-temp",
        "--cpus", "--tjmax", "--bclk-mhz", "--ctor-mode", "--mode", "--capture"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }
    if (opts.hasValue("--capture") && opts.hasFlag("--probe-vrm")) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "--probe-vrm cannot be combined with --capture", {});
    }

    core::R84S07Mode mode = core::R84S07Mode::SafeHardwareMode;
    if (!parseS07Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    std::uint64_t vrmCode64 = 2u; // Default generic vrm_parent
    std::int64_t ctorMode = 1;
    std::int64_t tjMax = 100;
    double bclkMhz = 100.0;
    double vrmVoltageMv = 1250.0;
    double vrmPower = 150.0;
    double vrmTemp = 50.0;
    double sioVcoreMv = 1240.0;
    double avgFreq = 5000.0;
    double slowestFreq = 4900.0;
    double fastestFreq = 5100.0;
    double avgTemp = 60.0;
    double hottestTemp = 68.0;

    if (!opts.getUInt64("--vrm-code", vrmCode64, parseErr, 255u, false, 2u) ||
        !opts.getInt64("--ctor-mode", ctorMode, parseErr, 0, 10, false, 1) ||
        !opts.getInt64("--tjmax", tjMax, parseErr, 1, 200, false, 100) ||
        !opts.getDouble("--bclk-mhz", bclkMhz, parseErr, 0.1, 1000.0, false, 100.0) ||
        !opts.getDouble("--vrm-voltage", vrmVoltageMv, parseErr, 0.0, 5000.0, false, 1250.0) ||
        !opts.getDouble("--vrm-power", vrmPower, parseErr, 0.0, 5000.0, false, 150.0) ||
        !opts.getDouble("--vrm-temp", vrmTemp, parseErr, -50.0, 250.0, false, 50.0) ||
        !opts.getDouble("--sio-vcore", sioVcoreMv, parseErr, 0.0, 5000.0, false, 1240.0) ||
        !opts.getDouble("--avg-freq", avgFreq, parseErr, 0.0, 20000.0, false, 5000.0) ||
        !opts.getDouble("--slowest-freq", slowestFreq, parseErr, 0.0, 20000.0, false, 4900.0) ||
        !opts.getDouble("--fastest-freq", fastestFreq, parseErr, 0.0, 20000.0, false, 5100.0) ||
        !opts.getDouble("--avg-temp", avgTemp, parseErr, -50.0, 250.0, false, 60.0) ||
        !opts.getDouble("--hottest-temp", hottestTemp, parseErr, -50.0, 250.0, false, 68.0)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (opts.hasValue("--vrm-voltage-mv") &&
        !opts.getDouble("--vrm-voltage-mv", vrmVoltageMv, parseErr, 0.0, 5000.0, true, 1250.0)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (opts.hasValue("--sio-vcore-mv") &&
        !opts.getDouble("--sio-vcore-mv", sioVcoreMv, parseErr, 0.0, 5000.0, true, 1240.0)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    std::vector<unsigned> cpus;
    if (opts.hasValue("--cpus") && !parseCpuIdList(opts.getString("--cpus"), cpus, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    core::R84PfVrmInputs vrmIn;
    vrmIn.vrmCode = static_cast<std::uint32_t>(vrmCode64);
    vrmIn.boardUseSioVcoreFlag23b = opts.hasFlag("--use-sio-vcore-23b");
    vrmIn.boardUseSioVcoreFlag23c = opts.hasFlag("--use-sio-vcore-23c");
    vrmIn.vrmVoltageMv = vrmVoltageMv;
    vrmIn.vrmPowerW = vrmPower;
    vrmIn.vrmTempC = vrmTemp;
    vrmIn.sioVcoreMv = sioVcoreMv;

    if (opts.hasValue("--capture")) {
        std::string rawText;
        Json root;
        std::string capErr;
        int capRc = 0;
        if (!parseJsonFile(opts.getString("--capture"), rawText, root, capErr, capRc)) {
            return r9EmitEnvelope(out, args[0], 3, capRc, capErr, {
                {"subcommand", quote("pf-monitor")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        if (isBoardPanelCaptureObject(root)) {
            const core::BoardPanelResult bp = core::decodeBoardPanelCapture(rawText);
            if (bp.error == 0 && bp.action != "r84-s07-pf-monitor") {
                return r9EmitEnvelope(out, args[0], 3, -EINVAL,
                                      "Capture action mismatch for pf-monitor: " + bp.action, {
                    {"subcommand", quote("pf-monitor")},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            const int exitCode = (bp.error == 0) ? 0 : 3;
            return r9EmitEnvelope(out, args[0], exitCode, bp.error,
                                  bp.error == 0 ? std::string() : bp.detail, {
                {"subcommand", quote("pf-monitor")},
                {"feature_id", quote(kFeatureIdD11)},
                {"domain", quote(kDomainD11)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"capture_action", quote(bp.action)},
                {"panel", quote(bp.panel)},
                {"detail", quote(bp.detail)},
                {"fields", jsonBoardPanelFields(bp.fields)}
            });
        }

        try {
            if (!opts.hasValue("--vrm-code") && root.has("vrm_code")) {
                vrmIn.vrmCode = static_cast<std::uint32_t>(jsonToUInt64Flex(root.at("vrm_code"), "vrm_code", 255u));
            }
            if (!opts.hasValue("--vrm-voltage") && !opts.hasValue("--vrm-voltage-mv")) {
                if (root.has("vrm_voltage_mv")) {
                    vrmIn.vrmVoltageMv = jsonToDouble(root.at("vrm_voltage_mv"), "vrm_voltage_mv");
                } else if (root.has("vrm_voltage_v")) {
                    vrmIn.vrmVoltageMv = jsonToDouble(root.at("vrm_voltage_v"), "vrm_voltage_v") * 1000.0;
                }
            }
            if (!opts.hasValue("--vrm-power") && root.has("vrm_power_w")) {
                vrmIn.vrmPowerW = jsonToDouble(root.at("vrm_power_w"), "vrm_power_w");
            }
            if (!opts.hasValue("--vrm-temp") && root.has("vrm_temp_c")) {
                vrmIn.vrmTempC = jsonToDouble(root.at("vrm_temp_c"), "vrm_temp_c");
            }
            if (!opts.hasValue("--sio-vcore") && !opts.hasValue("--sio-vcore-mv")) {
                if (root.has("sio_vcore_mv")) {
                    vrmIn.sioVcoreMv = jsonToDouble(root.at("sio_vcore_mv"), "sio_vcore_mv");
                } else if (root.has("sio_vcore_v")) {
                    vrmIn.sioVcoreMv = jsonToDouble(root.at("sio_vcore_v"), "sio_vcore_v") * 1000.0;
                }
            }
            if (!opts.hasFlag("--use-sio-vcore-23b") && root.has("use_sio_vcore_23b")) {
                vrmIn.boardUseSioVcoreFlag23b = jsonToBool(root.at("use_sio_vcore_23b"), "use_sio_vcore_23b");
            }
            if (!opts.hasFlag("--use-sio-vcore-23c") && root.has("use_sio_vcore_23c")) {
                vrmIn.boardUseSioVcoreFlag23c = jsonToBool(root.at("use_sio_vcore_23c"), "use_sio_vcore_23c");
            }
            if (!opts.hasValue("--avg-freq") && root.has("avg_freq_mhz")) {
                avgFreq = jsonToDouble(root.at("avg_freq_mhz"), "avg_freq_mhz");
            }
            if (!opts.hasValue("--slowest-freq") && root.has("slowest_freq_mhz")) {
                slowestFreq = jsonToDouble(root.at("slowest_freq_mhz"), "slowest_freq_mhz");
            }
            if (!opts.hasValue("--fastest-freq") && root.has("fastest_freq_mhz")) {
                fastestFreq = jsonToDouble(root.at("fastest_freq_mhz"), "fastest_freq_mhz");
            }
            if (!opts.hasValue("--avg-temp") && root.has("avg_temp_c")) {
                avgTemp = jsonToDouble(root.at("avg_temp_c"), "avg_temp_c");
            }
            if (!opts.hasValue("--hottest-temp") && root.has("hottest_temp_c")) {
                hottestTemp = jsonToDouble(root.at("hottest_temp_c"), "hottest_temp_c");
            }
            if (!opts.hasValue("--ctor-mode") && root.has("ctor_mode")) {
                ctorMode = jsonToInt64(root.at("ctor_mode"), "ctor_mode", 0, 10);
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, args[0], 3, -EINVAL, ex.what(), {
                {"subcommand", quote("pf-monitor")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    const bool probeVrm = opts.hasFlag("--probe-vrm");
    const bool hasExplicitVrmCode = opts.hasValue("--vrm-code");
    const bool hasExplicitVrmVoltage =
        opts.hasValue("--vrm-voltage") || opts.hasValue("--vrm-voltage-mv");
    const bool hasExplicitVrmPower = opts.hasValue("--vrm-power");
    const bool hasExplicitVrmTemp = opts.hasValue("--vrm-temp");
    const bool hasExplicitSioVcore =
        opts.hasValue("--sio-vcore") || opts.hasValue("--sio-vcore-mv");
    const bool hasExplicitVrmReading =
        hasExplicitVrmVoltage || hasExplicitVrmPower ||
        hasExplicitVrmTemp || hasExplicitSioVcore;

    bool hardwareAccessed = false;
    bool offline = true;
    bool useCpuOnlyModel = false;
    bool hasEvaluatedVrm = false;
    core::R84PfVrmReading vrm;
    std::vector<unsigned> queriedCpus;
    core::R84PfCpuVendor liveVendor = core::R84PfCpuVendor::Intel;
    std::string liveFreqSource;
    std::string liveTempSource;
    bool liveTempAvailable = false;
    bool liveIsZen5 = false;

    const bool liveMode = !opts.hasValue("--capture") &&
                          (opts.hasFlag("--live-msr") || opts.hasValue("--cpus") || probeVrm) &&
                          ctorMode == 1;

    if (liveMode) {
        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int openRc = hw.acquire(bundle, &hwErr);
        if (openRc != 0 || !bundle.hasLowLevel()) {
            const int err = (openRc != 0) ? openRc : -ENODEV;
            return r9EmitEnvelope(out, args[0], 3, err,
                                  hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                {"subcommand", quote("pf-monitor")},
                {"feature_id", quote(kFeatureIdD11)},
                {"domain", quote(kDomainD11)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (cpus.empty()) {
#ifdef __linux__
            cpus = resolveLinuxPhysicalCoreCpus();
#else
            cpus.push_back(0u);
#endif
        }
        core::R84OsTempFallbackFn k10Fallback = [](double &avgCOut, double &maxCOut) -> int {
            return platform::readLinuxK10TempC(avgCOut, maxCOut);
        };
        const core::R84PfLiveCpuTelemetryResult liveRes = core::readPfLiveCpuTelemetry(
            *bundle.lowLevel, cpus, static_cast<int>(tjMax), bclkMhz, mode, k10Fallback);
        if (liveRes.error != 0) {
            const bool touchedMsr = (liveRes.vendor != core::R84PfCpuVendor::Unsupported);
            const std::string detailMsg = liveRes.detail.empty()
                ? ("Live CPU telemetry read failed: " + r9ErrnoMessage(liveRes.error))
                : (liveRes.detail + ": " + r9ErrnoMessage(liveRes.error));
            return r9EmitEnvelope(out, args[0], 3, liveRes.error, detailMsg, {
                {"subcommand", quote("pf-monitor")},
                {"feature_id", quote(kFeatureIdD11)},
                {"domain", quote(kDomainD11)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(touchedMsr)},
                {"cpu_vendor", quote(core::pfCpuVendorName(liveRes.vendor))}
            });
        }
        avgFreq = liveRes.avgFreqMhz;
        slowestFreq = liveRes.slowestFreqMhz;
        fastestFreq = liveRes.fastestFreqMhz;
        avgTemp = liveRes.avgTempC;
        hottestTemp = liveRes.hottestTempC;
        queriedCpus = liveRes.cpusQueried;
        liveVendor = liveRes.vendor;
        liveFreqSource = liveRes.freqSource;
        liveTempSource = liveRes.tempSource;
        liveTempAvailable = liveRes.tempAvailable;
        liveIsZen5 = liveRes.isZen5;
        hardwareAccessed = true;
        offline = false;

        // Live VRM policy: NEVER fabricate hardcoded 1250 mV / 150 W / 50 C placeholders!
        if (probeVrm) {
            const core::R8ExecutionMode r8ExecMode =
                (mode == core::R84S07Mode::FaithfulElfReplay)
                    ? core::R8ExecutionMode::FaithfulElfReplay
                    : core::R8ExecutionMode::SafeHardwareWrite;
            const core::R8VrmProbeContext probeCtx =
                core::buildPfVrmProbeContext(bundle.lowLevel.get(), liveVendor, bundle.dmiBoardName);
            const core::R84PfLiveVrmProbeResult probeRes =
                core::probePfLiveVrm(bundle.makeVrmFactoryDeps(false, r8ExecMode), probeCtx, mode);
            if (probeRes.available) {
                vrmIn = core::R84PfVrmInputs();
                vrmIn.vrmCode = probeRes.vrmCode;
                vrmIn.vrmVoltageMv = probeRes.reading.voltageMv;
                vrmIn.vrmPowerW = probeRes.reading.powerW;
                vrmIn.vrmTempC = probeRes.reading.tempC;
                vrm = probeRes.reading;
                useCpuOnlyModel = false;
            } else {
                vrmIn = core::R84PfVrmInputs();
                vrm = core::makeUnavailablePfVrmReading("probe_unavailable");
                useCpuOnlyModel = true;
            }
            hasEvaluatedVrm = true;
        } else if (!hasExplicitVrmCode && !hasExplicitVrmReading) {
            // Bare --live-msr / --cpus: zero out VRM fields and report real live CPU MSR telemetry.
            vrmIn = core::R84PfVrmInputs();
            vrm = core::makeUnavailablePfVrmReading("unavailable");
            useCpuOnlyModel = true;
            hasEvaluatedVrm = true;
        } else if (hasExplicitVrmCode && !hasExplicitVrmReading) {
            // Explicit --vrm-code without readings: preserve driver_tag/flags and --vrm-code 0 -> -ENODEV,
            // while zeroing unprovided voltage/power/temp (no fake 1250/150/50!).
            vrmIn.vrmCode = static_cast<std::uint32_t>(vrmCode64);
            vrmIn.vrmVoltageMv = 0.0;
            vrmIn.vrmPowerW = 0.0;
            vrmIn.vrmTempC = 0.0;
            vrmIn.sioVcoreMv = 0.0;
            vrm = core::evaluatePfVrmReading(vrmIn, mode);
            if (vrm.error == 0) {
                vrm.vrmAvailable = false;
                vrm.vrmSource = "code_only_no_reading";
            }
            useCpuOnlyModel = false;
            hasEvaluatedVrm = true;
        } else {
            // Explicit caller VRM readings in live mode: honor explicit values, zero unprovided ones.
            vrmIn.vrmCode = static_cast<std::uint32_t>(vrmCode64);
            vrmIn.vrmVoltageMv = hasExplicitVrmVoltage ? vrmVoltageMv : 0.0;
            vrmIn.vrmPowerW = hasExplicitVrmPower ? vrmPower : 0.0;
            vrmIn.vrmTempC = hasExplicitVrmTemp ? vrmTemp : 0.0;
            vrmIn.sioVcoreMv = hasExplicitSioVcore ? sioVcoreMv : 0.0;
            vrm = core::evaluatePfVrmReading(vrmIn, mode);
            if (vrm.error == 0) {
                vrm.vrmAvailable = true;
                vrm.vrmSource = "cli_override";
            }
            useCpuOnlyModel = false;
            hasEvaluatedVrm = true;
        }
    }

    core::R84MainWindow2Model mw = useCpuOnlyModel
        ? core::R84MainWindow2Model::createMode1CpuOnly(mode)
        : core::R84MainWindow2Model::createMode1(static_cast<int>(ctorMode), vrmIn.vrmCode, mode);

    if (ctorMode != 1) {
        return r9EmitEnvelope(out, args[0], 0, 0, "", {
            {"subcommand", quote("pf-monitor")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(modeName(mode))},
            {"window_mode", quote("cores_scaling")},
            {"window_title", quote(mw.windowTitle())},
            {"chart_title", quote(mw.chartTitle())},
            {"static_series_names", jsonStringVector(mw.staticSeriesNames())}
        });
    }

    if (!hasEvaluatedVrm) {
        vrm = core::evaluatePfVrmReading(vrmIn, mode);
        if (vrm.error == 0) {
            vrm.vrmAvailable = true;
            vrm.vrmSource = opts.hasValue("--capture") ? "capture" : "offline_input";
        }
    }
    if (mw.initError() != 0 || vrm.error != 0) {
        const int err = (mw.initError() != 0) ? mw.initError() : vrm.error;
        return r9EmitEnvelope(out, args[0], 3, err,
                              !mw.warningMessage().empty() ? mw.warningMessage() : vrm.warningMessage, {
            {"subcommand", quote("pf-monitor")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(offline)},
            {"hardware_accessed", boolean(hardwareAccessed)},
            {"mode", quote(modeName(mode))},
            {"vrm_code", number(static_cast<double>(vrmIn.vrmCode))},
            {"vrm_available", boolean(false)},
            {"vrm_source", quote(vrm.vrmSource)},
            {"driver_tag", quote(vrm.driverTag)},
            {"polling_enabled", boolean(mw.pollingEnabled())},
            {"would_exit_process", boolean(mw.wouldExitProcess() || vrm.wouldExitProcess)},
            {"warning_title", quote(mw.warningTitle())},
            {"warning_message", quote(mw.warningMessage())}
        });
    }

    const int tickRc = mw.tickPfMonitorWithReading(
        vrm, avgFreq, slowestFreq, fastestFreq, avgTemp, hottestTemp);
    const std::string tooltip = vrm.vrmAvailable
        ? mw.hoverPoint(core::R84TooltipKind::Voltage, mw.chart().xCursor(), vrm.voltageMv, true)
        : ("Voltage: N/A (" + vrm.vrmSource + ")");

    Fields pfData = {
        {"subcommand", quote("pf-monitor")},
        {"feature_id", quote(kFeatureIdD11)},
        {"domain", quote(kDomainD11)},
        {"offline", boolean(offline)},
        {"hardware_accessed", boolean(hardwareAccessed)},
        {"mode", quote(modeName(mode))},
        {"window_mode", quote("pf_monitor")},
        {"window_title", quote(mw.windowTitle())},
        {"chart_title", quote(mw.chartTitle())},
        {"timer_interval_ms", number(static_cast<double>(mw.timerIntervalMs()))},
        {"polling_enabled", boolean(mw.pollingEnabled())},
        {"would_exit_process", boolean(mw.wouldExitProcess())},
        {"vrm_code", number(static_cast<double>(vrmIn.vrmCode))},
        {"vrm_available", boolean(vrm.vrmAvailable)},
        {"vrm_source", quote(vrm.vrmSource)},
        {"driver_tag", quote(vrm.driverTag)},
        {"stop_br_called", boolean(vrm.stopBrCalled)},
        {"stop_ec_called", boolean(vrm.stopEcCalled)},
        {"voltage_mv", number(vrm.voltageMv)},
        {"power_w", number(vrm.powerW)},
        {"vrm_temp_c", number(vrm.tempC)},
        {"avg_freq_mhz", number(avgFreq)},
        {"slowest_freq_mhz", number(slowestFreq)},
        {"fastest_freq_mhz", number(fastestFreq)},
        {"avg_core_temp_c", number(avgTemp)},
        {"hottest_core_temp_c", number(hottestTemp)},
        {"cpus_queried", jsonUintVector(queriedCpus)},
        {"tooltip_sample", quote(tooltip)}
    };
    if (hardwareAccessed) {
        pfData.push_back({"cpu_vendor", quote(core::pfCpuVendorName(liveVendor))});
        pfData.push_back({"freq_source", quote(liveFreqSource)});
        pfData.push_back({"temp_source", quote(liveTempSource)});
        pfData.push_back({"temp_available", boolean(liveTempAvailable)});
        pfData.push_back({"is_zen5", boolean(liveIsZen5)});
    }
    return r9EmitEnvelope(out, args[0], tickRc == 0 ? 0 : 3, tickRc,
                          tickRc == 0 ? std::string() : r9ErrnoMessage(tickRc), pfData);
}

// ---------------------------------------------------------------------------
// Subcommand 7: vclamp-monitor (Dynamic VClamp EC Bank 3 @ 6.25 mV/LSB)
// ---------------------------------------------------------------------------
int runVClampMonitor(const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {
        "--json", "--amd", "--intel", "--include-curves"
    };
    const std::vector<std::string> allowedKeys = {
        "--board", "--temp-c", "--amd-temp-c", "--intel-temp-c",
        "--sio-vcore-mv", "--cold-temp-c", "--hot-temp-c", "--capture"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }
    if (opts.hasFlag("--amd") && opts.hasFlag("--intel")) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Conflicting flags: --amd and --intel", {});
    }

    const bool explicitAmd = opts.hasFlag("--amd");
    const bool explicitIntel = opts.hasFlag("--intel");
    const bool hasCliBoard = opts.hasValue("--board");
    bool isAmd = explicitAmd;
    bool isAmdAutoDetected = false;
    std::string boardProduct = opts.getString("--board");
    std::string boardProductSource = hasCliBoard ? "cli" : "none";
    double tempC = 50.0;
    double amdTempC = 50.0;
    double intelTempC = 50.0;
    double sioVcoreMv = 1200.0;
    double coldTempC = 20.0;
    double hotTempC = 80.0;

    if (!opts.getDouble("--temp-c", tempC, parseErr, -50.0, 200.0, false, 50.0) ||
        !opts.getDouble("--amd-temp-c", amdTempC, parseErr, -50.0, 200.0, false, tempC) ||
        !opts.getDouble("--intel-temp-c", intelTempC, parseErr, -50.0, 200.0, false, tempC) ||
        !opts.getDouble("--sio-vcore-mv", sioVcoreMv, parseErr, 0.0, 5000.0, false, 1200.0) ||
        !opts.getDouble("--cold-temp-c", coldTempC, parseErr, 0.0, 100.0, false, 20.0) ||
        !opts.getDouble("--hot-temp-c", hotTempC, parseErr, 0.0, 100.0, false, 80.0)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (hotTempC < coldTempC) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, "--hot-temp-c must be >= --cold-temp-c", {});
    }

    const bool includeCurves = opts.hasFlag("--include-curves");

    auto emitVClampData = [&](bool offline,
                              bool hardwareAccessed,
                              const core::R84MainWindow2Model &mw,
                              const core::R84DynamicVClampSample &sample) -> int {
        const core::R84DynamicVClampCurves &c = mw.vclampCurves();
        Fields data = {
            {"subcommand", quote("vclamp-monitor")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(offline)},
            {"hardware_accessed", boolean(hardwareAccessed)},
            {"is_amd", boolean(c.isAmd)},
            {"is_amd_auto_detected", boolean(isAmdAutoDetected)},
            {"board_product", quote(boardProduct)},
            {"board_product_source", quote(boardProductSource)},
            {"ec_mv_per_lsb", number(core::R84DynamicVClampCurves::kEcMvPerLsb)},
            {"raw_pair_36_37", quote(r9HexString(c.rawPair36_37, 2u))},
            {"raw_pair_38_39", quote(r9HexString(c.rawPair38_39, 2u))},
            {"raw_pair_3a_3b", quote(r9HexString(c.rawPair3a_3b, 2u))},
            {"pair_36_37_mv", number(c.pair36_37Mv)},
            {"pair_38_39_mv", number(c.pair38_39Mv)},
            {"pair_3a_3b_mv", number(c.pair3a_3bMv)},
            {"vmax_baseline_mv", number(c.vMaxBaselineMv)},
            {"vmin_baseline_mv", number(c.vMinBaselineMv)},
            {"sample_temp_c", number(sample.tempC)},
            {"sample_voltage_mv", number(sample.voltageMv)},
            {"applied_111_multiplier", boolean(sample.applied111Multiplier)},
            {"zone", quote(vclampZoneName(sample.zone))},
            {"timer_interval_ms", number(static_cast<double>(mw.timerIntervalMs()))},
            {"curve_point_count", number(static_cast<double>(c.vMaxCurve.size()))}
        };
        if (includeCurves) {
            std::vector<std::string> vmaxArr;
            std::vector<std::string> vminArr;
            vmaxArr.reserve(c.vMaxCurve.size());
            vminArr.reserve(c.vMinCurve.size());
            for (std::size_t i = 0; i < c.vMaxCurve.size(); ++i) {
                vmaxArr.push_back(jsonPointObject(c.vMaxCurve[i]));
            }
            for (std::size_t i = 0; i < c.vMinCurve.size(); ++i) {
                vminArr.push_back(jsonPointObject(c.vMinCurve[i]));
            }
            data.push_back({"vmax_curve", array(vmaxArr)});
            data.push_back({"vmin_curve", array(vminArr)});
        }
        return r9EmitEnvelope(out, args[0], 0, 0, "", data);
    };

    if (opts.hasValue("--capture")) {
        std::string rawText;
        Json root;
        std::string capErr;
        int capRc = 0;
        if (!parseJsonFile(opts.getString("--capture"), rawText, root, capErr, capRc)) {
            return r9EmitEnvelope(out, args[0], 3, capRc, capErr, {
                {"subcommand", quote("vclamp-monitor")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        if (isBoardPanelCaptureObject(root)) {
            const core::BoardPanelResult bp = core::decodeBoardPanelCapture(rawText);
            if (bp.error == 0 && bp.action != "r84-s07-dynamic-vclamp") {
                return r9EmitEnvelope(out, args[0], 3, -EINVAL,
                                      "Capture action mismatch for vclamp-monitor: " + bp.action, {
                    {"subcommand", quote("vclamp-monitor")},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            const int exitCode = (bp.error == 0) ? 0 : 3;
            return r9EmitEnvelope(out, args[0], exitCode, bp.error,
                                  bp.error == 0 ? std::string() : bp.detail, {
                {"subcommand", quote("vclamp-monitor")},
                {"feature_id", quote(kFeatureIdD11)},
                {"domain", quote(kDomainD11)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"capture_action", quote(bp.action)},
                {"panel", quote(bp.panel)},
                {"detail", quote(bp.detail)},
                {"fields", jsonBoardPanelFields(bp.fields)}
            });
        }

        CaptureEcTransport ec;
        try {
            if (!explicitAmd && !explicitIntel && root.has("is_amd")) {
                isAmd = jsonToBool(root.at("is_amd"), "is_amd");
            }
            if (!hasCliBoard && root.has("board_product")) {
                boardProduct = jsonToString(root.at("board_product"), "board_product");
                boardProductSource = boardProduct.empty() ? "none" : "capture";
            }
            if (!opts.hasValue("--temp-c") && root.has("temp_c")) {
                const double t = jsonToDouble(root.at("temp_c"), "temp_c");
                if (!opts.hasValue("--amd-temp-c")) amdTempC = t;
                if (!opts.hasValue("--intel-temp-c")) intelTempC = t;
            }
            if (!opts.hasValue("--sio-vcore-mv") && root.has("sio_vcore_mv")) {
                sioVcoreMv = jsonToDouble(root.at("sio_vcore_mv"), "sio_vcore_mv");
            }
            if (!opts.hasValue("--cold-temp-c") && root.has("cold_temp_c")) {
                coldTempC = jsonToDouble(root.at("cold_temp_c"), "cold_temp_c");
            }
            if (!opts.hasValue("--hot-temp-c") && root.has("hot_temp_c")) {
                hotTempC = jsonToDouble(root.at("hot_temp_c"), "hot_temp_c");
            }
            if (hotTempC < coldTempC) {
                throw std::invalid_argument("Capture hot_temp_c must be >= cold_temp_c");
            }

            const char *const regKeys[6] = {"ec_36", "ec_37", "ec_38", "ec_39", "ec_3a", "ec_3b"};
            const std::uint8_t regOffsets[6] = {0x36u, 0x37u, 0x38u, 0x39u, 0x3au, 0x3bu};
            for (std::size_t i = 0; i < 6u; ++i) {
                ec.setByte(3u, regOffsets[i],
                           static_cast<std::uint8_t>(jsonToUInt64Flex(root.at(regKeys[i]), regKeys[i], 255u)));
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, args[0], 3, -EINVAL, ex.what(), {
                {"subcommand", quote("vclamp-monitor")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        const std::vector<std::string> labels(1u, "Dynamic VClamp");
        core::R84MainWindow2Model mw = core::R84MainWindow2Model::createDynamicVClamp(
            labels, isAmd, ec, coldTempC, hotTempC);
        if (mw.initError() != 0) {
            return r9EmitEnvelope(out, args[0], 3, mw.initError(),
                                  "Failed decoding Dynamic VClamp EC bank 3: " + r9ErrnoMessage(mw.initError()), {
                {"subcommand", quote("vclamp-monitor")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        const core::R84DynamicVClampSample sample =
            mw.tickDynamicVClamp(boardProduct, amdTempC, intelTempC, sioVcoreMv);
        return emitVClampData(true, false, mw, sample);
    }

    // Live hardware EC Bank 3 read via R9CliLazyHardware -> bundle.ec
    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int openRc = hw.acquire(bundle, &hwErr);
    if (openRc != 0 || !bundle.ec) {
        const int err = (openRc != 0) ? openRc : -ENODEV;
        return r9EmitEnvelope(out, args[0], 3, err,
                              hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
            {"subcommand", quote("vclamp-monitor")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }

    // Live-mode-only AMD auto-detection (PCI 0:0:0 0x1022/0x1002 or CPUID AuthenticAMD)
    // and bounded Linux DMI baseboard product auto-population when omitted on CLI.
    if (!explicitAmd && !explicitIntel) {
        const LiveAmdDetectResult det = detectLiveVClampAmdHost(bundle.lowLevel.get());
        if (det.detected) {
            isAmd = det.isAmd;
            isAmdAutoDetected = true;
        }
    }
    if (!hasCliBoard) {
        const std::string dmiBoard = platform::readLinuxDmiBoardName();
        if (!dmiBoard.empty()) {
            boardProduct = dmiBoard;
            boardProductSource = "dmi";
        } else {
            boardProductSource = "none";
        }
    }

    const std::vector<std::string> labels(1u, "Dynamic VClamp");
    core::R84MainWindow2Model mw = core::R84MainWindow2Model::createDynamicVClamp(
        labels, isAmd, *bundle.ec, coldTempC, hotTempC);
    if (mw.initError() != 0) {
        return r9EmitEnvelope(out, args[0], 3, mw.initError(),
                              "Live EC bank 3 read (0x36..0x3B) failed: " + r9ErrnoMessage(mw.initError()), {
            {"subcommand", quote("vclamp-monitor")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)}
        });
    }
    const core::R84DynamicVClampSample sample =
        mw.tickDynamicVClamp(boardProduct, amdTempC, intelTempC, sioVcoreMv);
    return emitVClampData(false, true, mw, sample);
}

// ---------------------------------------------------------------------------
// Subcommand 8: intel-temp-freq (readIntelTjTemp / AvgMinMaxFreq / AvgFreq)
// ---------------------------------------------------------------------------
int runIntelTempFreq(const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> allowedFlags = {"--json", "--arl-nvl"};
    const std::vector<std::string> allowedKeys = {
        "--cpus", "--tjmax", "--bclk-mhz", "--granular-minus", "--mode", "--capture"
    };
    if (opts.parse(args, 2u, allowedFlags, allowedKeys, parseErr) != 0) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {});
    }

    core::R84S07Mode mode = core::R84S07Mode::SafeHardwareMode;
    if (!parseS07Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    std::int64_t tjMax = 100;
    double bclkMhz = 100.0;
    if (!opts.getInt64("--tjmax", tjMax, parseErr, 1, 200, false, 100) ||
        !opts.getDouble("--bclk-mhz", bclkMhz, parseErr, 0.1, 1000.0, false, 100.0)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    std::vector<unsigned> cpus;
    if (opts.hasValue("--cpus") && !parseCpuIdList(opts.getString("--cpus"), cpus, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    std::vector<double> granularMinus;
    if (opts.hasValue("--granular-minus") &&
        !parseDoubleList(opts.getString("--granular-minus"), granularMinus, parseErr)) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL, parseErr, {});
    }

    bool isArlOrNvl = opts.hasFlag("--arl-nvl");

    auto executeOnBus = [&](core::R8LowLevelBus &bus,
                            const std::vector<unsigned> &coreCpus,
                            bool offline,
                            bool hardwareAccessed) -> int {
        const core::R84IntelTjTempResult tj =
            core::readIntelTjTemp(bus, coreCpus, static_cast<int>(tjMax), mode);
        const core::R84IntelAvgMinMaxFreqResult mm =
            core::readIntelAvgMinMaxFreq(bus, coreCpus, bclkMhz, mode);
        const core::R84IntelAvgFreqResult avg =
            core::readIntelAvgFreq(bus, coreCpus, bclkMhz, isArlOrNvl, granularMinus, mode);

        const int firstErr = (tj.error != 0) ? tj.error : ((mm.error != 0) ? mm.error : avg.error);
        const std::string detail = (firstErr == 0)
            ? std::string()
            : ("Intel MSR telemetry read failed: " + r9ErrnoMessage(firstErr));

        return r9EmitEnvelope(out, args[0], firstErr == 0 ? 0 : 3, firstErr, detail, {
            {"subcommand", quote("intel-temp-freq")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(offline)},
            {"hardware_accessed", boolean(hardwareAccessed)},
            {"mode", quote(modeName(mode))},
            {"tjmax_c", number(static_cast<double>(tjMax))},
            {"bclk_mhz", number(bclkMhz)},
            {"is_arl_or_nvl", boolean(isArlOrNvl)},
            {"temp", object({
                {"error", number(static_cast<double>(tj.error))},
                {"avg_temp_c", number(static_cast<double>(tj.avgTempC))},
                {"max_temp_c", number(static_cast<double>(tj.maxTempC))},
                {"msr_used", quote(r9HexString(tj.msrUsed, 0u))},
                {"mask_used", quote(r9HexString(tj.maskUsed, 1u))},
                {"cpus_queried", jsonUintVector(tj.cpusQueried)},
                {"legacy_div_by_zero_witness", boolean(tj.legacyDivByZeroWitness)}
            })},
            {"freq_minmax", object({
                {"error", number(static_cast<double>(mm.error))},
                {"avg_mhz", number(mm.avgMhz)},
                {"min_mhz", number(mm.minMhz)},
                {"max_mhz", number(mm.maxMhz)},
                {"bclk_used_mhz", number(mm.bclkUsedMhz)},
                {"cpus_queried", jsonUintVector(mm.cpusQueried)},
                {"legacy_div_by_zero_witness", boolean(mm.legacyDivByZeroWitness)}
            })},
            {"freq_avg", object({
                {"error", number(static_cast<double>(avg.error))},
                {"avg_mhz", number(static_cast<double>(avg.avgMhz))},
                {"exact_avg_mhz", number(avg.exactAvgMhz)},
                {"bclk_provided_mhz", number(avg.bclkProvidedMhz)},
                {"bclk_applied_mhz", number(avg.bclkAppliedMhz)},
                {"cpus_queried", jsonUintVector(avg.cpusQueried)}
            })}
        });
    };

    if (opts.hasValue("--capture")) {
        std::string rawText;
        Json root;
        std::string capErr;
        int capRc = 0;
        if (!parseJsonFile(opts.getString("--capture"), rawText, root, capErr, capRc)) {
            return r9EmitEnvelope(out, args[0], 3, capRc, capErr, {
                {"subcommand", quote("intel-temp-freq")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        CaptureMsrBus capBus;
        try {
            if (cpus.empty() && root.has("cpus")) {
                const Json &ca = root.at("cpus");
                if (ca.kind != Json::Array) throw std::invalid_argument("Expected cpus array");
                for (std::size_t i = 0; i < ca.items.size(); ++i) {
                    cpus.push_back(static_cast<unsigned>(jsonToUInt64Flex(ca.items[i], "cpus[]", 1048575u)));
                }
            }
            if (!opts.hasValue("--tjmax") && root.has("tjmax")) {
                tjMax = jsonToInt64(root.at("tjmax"), "tjmax", 1, 200);
            }
            if (!opts.hasValue("--bclk-mhz") && root.has("bclk_mhz")) {
                bclkMhz = jsonToDouble(root.at("bclk_mhz"), "bclk_mhz");
            }
            if (!opts.hasFlag("--arl-nvl") && root.has("is_arl_or_nvl")) {
                isArlOrNvl = jsonToBool(root.at("is_arl_or_nvl"), "is_arl_or_nvl");
            }
            if (granularMinus.empty() && root.has("granular_minus")) {
                const Json &ga = root.at("granular_minus");
                if (ga.kind != Json::Array) throw std::invalid_argument("Expected granular_minus array");
                for (std::size_t i = 0; i < ga.items.size(); ++i) {
                    granularMinus.push_back(jsonToDouble(ga.items[i], "granular_minus[]"));
                }
            }
            if (root.has("msrs")) {
                const Json &ma = root.at("msrs");
                if (ma.kind != Json::Array) throw std::invalid_argument("Expected msrs array");
                for (std::size_t i = 0; i < ma.items.size(); ++i) {
                    const Json &entry = ma.items[i];
                    if (entry.kind != Json::Object) throw std::invalid_argument("Expected msrs[] object");
                    const unsigned cpu = static_cast<unsigned>(jsonToUInt64Flex(entry.at("cpu"), "cpu", 1048575u));
                    const std::uint32_t reg = static_cast<std::uint32_t>(jsonToUInt64Flex(entry.at("reg"), "reg", 0xffffffffu));
                    const std::uint64_t val = jsonToUInt64Flex(entry.at("value"), "value");
                    capBus.setMsr(cpu, reg, val);
                }
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, args[0], 3, -EINVAL, ex.what(), {
                {"subcommand", quote("intel-temp-freq")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        return executeOnBus(capBus, cpus, true, false);
    }

    // Live hardware MSR read via R9CliLazyHardware
    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int openRc = hw.acquire(bundle, &hwErr);
    if (openRc != 0 || !bundle.hasLowLevel()) {
        const int err = (openRc != 0) ? openRc : -ENODEV;
        return r9EmitEnvelope(out, args[0], 3, err,
                              hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
            {"subcommand", quote("intel-temp-freq")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }

    std::string cpuVendor;
    const int intelRc = core::r9RequireIntelLiveHost(bundle, &cpuVendor);
    if (intelRc != 0) {
        const std::string msg =
            "Intel-only command refused on non-Intel host" +
            (cpuVendor.empty() ? std::string() : (" (" + cpuVendor + ")"));
        return r9EmitEnvelope(out, args[0], 3, intelRc, msg, {
            {"subcommand", quote("intel-temp-freq")},
            {"feature_id", quote(kFeatureIdD11)},
            {"domain", quote(kDomainD11)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)},
            {"cpu_vendor", quote(cpuVendor)}
        });
    }

    if (cpus.empty()) {
#ifdef __linux__
        cpus = resolveLinuxPhysicalCoreCpus();
#else
        cpus.push_back(0u);
#endif
    }

    return executeOnBus(*bundle.lowLevel, cpus, false, true);
}

} // namespace

bool isR9D11Command(const std::string &name) {
    return name == kCmdUiUtil;
}

int runR9D11Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    if (args.empty() || !isR9D11Command(args[0])) {
        return r9EmitEnvelope(out, args.empty() ? std::string() : args[0],
                              2, -EINVAL, "Unknown R9 D11 command", {});
    }
    if (args.size() < 2u) {
        return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                              "Missing subcommand for r9-ui-util (expected: font-size, plot-export, "
                              "affinity-list, affinity-apply, affinity-oc, pf-monitor, vclamp-monitor, "
                              "intel-temp-freq)", {});
    }

    const std::string &sub = args[1];
    if (sub == "font-size") return runFontSize(args, out);
    if (sub == "plot-export") return runPlotExport(args, out);
    if (sub == "affinity-list") return runAffinityList(args, out, factory);
    if (sub == "affinity-apply") return runAffinityApply(args, out, factory);
    if (sub == "affinity-oc") return runAffinityOc(args, out, factory);
    if (sub == "pf-monitor") return runPfMonitor(args, out, factory);
    if (sub == "vclamp-monitor") return runVClampMonitor(args, out, factory);
    if (sub == "intel-temp-freq") return runIntelTempFreq(args, out, factory);

    return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                          "Unknown r9-ui-util subcommand: " + sub, {});
}

const char *r9D11HelpAppendix() {
    return "\nR9 D11 UI utility, affinity & monitoring commands:\n"
           "  r9-ui-util font-size [--size PT] [--initial-size PT] [--family NAME] [--clamp]\n"
           "                       [--old-elf-witness] [--mode safe|replay] [--capture FILE] [--json]\n"
           "  r9-ui-util plot-export [--variant mwindow4|mwindow5|mwindow6|mwindow7|chart|plot-view|inventory]\n"
           "                         [--points X:Y,...] [--title TEXT] [--x-label TEXT] [--y-label TEXT]\n"
           "                         [--format json|csv] [--width W] [--height H] [--wheel-delta N]\n"
           "                         [--curve0-visible BOOL] [--audit-teardown] [--include-inventory]\n"
           "                         [--mode safe|replay] [--capture FILE] [--output FILE] [--json]\n"
           "  r9-ui-util affinity-list [--pid PID] [--name NAME] [--limit N] [--include-affinity]\n"
           "                           [--capture FILE] [--json]\n"
           "  r9-ui-util affinity-apply --apply (--pid PID --threads LIST | --dump --threads LIST [--exempt NAME] |\n"
           "                            --process NAME [--threads LIST | --hotkey alt-d|alt-e|alt-f [--alt-e LIST] [--alt-f LIST]])\n"
           "                            [--logical-cpus N] [--mode safe|replay] [--capture FILE] [--json]\n"
           "  r9-ui-util affinity-oc --apply [--platform intel-adl|intel-spr|amd-tr5] [--profile ctl-d|ctl-e|ctl-f]\n"
           "                         [--ratio R] [--vcore-mv MV] [--bclk-mhz MHZ] [--current-ratio R] [--current-vcore-mv MV]\n"
           "                         [--eclk-mode N] [--cpus LIST] [--tr5-es] [--no-vrm] [--no-bclk]\n"
           "                         [--has-spr-pci-bdf] [--spr-pci-bus B] [--spr-pci-device D] [--spr-pci-function F]\n"
           "                         [--max-spr-polls N] [--mode safe|replay] [--capture FILE] [--json]\n"
           "  r9-ui-util pf-monitor [--vrm-code CODE] [--vrm-voltage V] [--vrm-power W] [--vrm-temp C]\n"
           "                        [--sio-vcore V] [--use-sio-vcore-23b] [--use-sio-vcore-23c]\n"
           "                        [--avg-freq MHZ] [--slowest-freq MHZ] [--fastest-freq MHZ]\n"
           "                        [--avg-temp C] [--hottest-temp C] [--live-msr] [--probe-vrm] [--cpus LIST]\n"
           "                        [--tjmax C] [--bclk-mhz MHZ] [--ctor-mode N] [--mode safe|replay]\n"
           "                        [--capture FILE] [--json]\n"
           "  r9-ui-util vclamp-monitor [--amd | --intel] [--board PRODUCT] [--temp-c C]\n"
           "                            [--amd-temp-c C] [--intel-temp-c C] [--sio-vcore-mv MV]\n"
           "                            [--cold-temp-c C] [--hot-temp-c C] [--include-curves]\n"
           "                            [--capture FILE] [--json]\n"
           "  r9-ui-util intel-temp-freq [--cpus LIST] [--tjmax C] [--bclk-mhz MHZ] [--arl-nvl]\n"
           "                             [--granular-minus LIST] [--mode safe|replay] [--capture FILE] [--json]\n";
}

} } // namespace octool::cli
