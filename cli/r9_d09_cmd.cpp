// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d09_cmd.h"
#include "r9_cli_common.h"
#include "json.h"

#include "core/board_panel.h"
#include "core/bounded_json.h"
#include "core/r84_s05_octvb_vf.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <map>
#include <ostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace cli {

namespace {

using core::BoardPanelField;
using core::BoardPanelResult;
using core::DieSenseProposalRow;
using core::OcGateStatus;
using core::OcmbLimits;
using core::OctvbBoostPlan;
using core::OctvbBoostRequest;
using core::OctvbEntry;
using core::R8Clock;
using core::R8LowLevelBus;
using core::R9LiveTransportBundle;
using core::S05ExecutionMode;
using core::S05IntelGen;
using core::S05LaunchDecision;
using core::S05ScrollBarAudit;
using core::S05VfTraceSession;
using core::VfCodecVariant;
using core::VfCurveSample;
using core::VfCurveSweepConfig;
using core::VfCurveSweepResult;
using core::VfPointEntry;

constexpr std::uint32_t kMsrFlexRatio = 0x194u;
constexpr std::uint32_t kMsrOcOptIn = 0x195u;
constexpr std::uint32_t kMsrTurboRatioLimit = 0x1ADu;

std::string trimCopy(const std::string &s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1u);
}

std::vector<std::string> splitByChar(const std::string &text, char sep) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t pos = text.find(sep, start);
        if (pos == std::string::npos) {
            parts.push_back(text.substr(start));
            break;
        }
        parts.push_back(text.substr(start, pos - start));
        start = pos + 1u;
    }
    return parts;
}

const char *genName(S05IntelGen gen) {
    switch (gen) {
    case S05IntelGen::LegacyCml: return "cml";
    case S05IntelGen::AdlRplRkl: return "adl";
    case S05IntelGen::ArrowLake: return "arl";
    case S05IntelGen::NovaLake: return "nvl";
    case S05IntelGen::SprHedt: return "spr";
    }
    return "adl";
}

const char *modeName(S05ExecutionMode mode) {
    return (mode == S05ExecutionMode::FaithfulElfReplay) ? "faithful" : "safe";
}

const char *boostKindName(OctvbBoostRequest::Kind kind) {
    switch (kind) {
    case OctvbBoostRequest::Kind::Plus1: return "plus1";
    case OctvbBoostRequest::Kind::Plus2: return "plus2";
    case OctvbBoostRequest::Kind::UntilMhz: return "until_mhz";
    }
    return "plus1";
}

bool parseGenOption(const R9CliOptions &opts,
                    S05IntelGen defaultGen,
                    S05IntelGen &out,
                    std::string &errorOut) {
    out = defaultGen;
    if (!opts.hasValue("--gen")) return true;
    const std::string g = opts.getString("--gen");
    if (g == "cml" || g == "legacy") {
        out = S05IntelGen::LegacyCml;
        return true;
    }
    if (g == "adl" || g == "rpl" || g == "rkl" || g == "z790") {
        out = S05IntelGen::AdlRplRkl;
        return true;
    }
    if (g == "arl") {
        out = S05IntelGen::ArrowLake;
        return true;
    }
    if (g == "nvl") {
        out = S05IntelGen::NovaLake;
        return true;
    }
    if (g == "spr" || g == "spr-ws" || g == "hedt") {
        out = S05IntelGen::SprHedt;
        return true;
    }
    errorOut = "Invalid --gen value (expected cml, adl, rpl, rkl, z790, arl, nvl, spr, spr-ws, or hedt): " + g;
    return false;
}

bool parseModeOption(const R9CliOptions &opts,
                     S05ExecutionMode &out,
                     std::string &errorOut) {
    out = S05ExecutionMode::SafeHardwareWrite;
    if (!opts.hasValue("--mode")) return true;
    const std::string m = opts.getString("--mode");
    if (m == "safe" || m == "SafeHardwareWrite") {
        out = S05ExecutionMode::SafeHardwareWrite;
        return true;
    }
    if (m == "faithful" || m == "FaithfulElfReplay") {
        out = S05ExecutionMode::FaithfulElfReplay;
        return true;
    }
    errorOut = "Invalid --mode value (expected safe or faithful): " + m;
    return false;
}

bool parseBoostKindOption(const std::string &text,
                          OctvbBoostRequest::Kind &out,
                          std::string &errorOut) {
    if (text == "+1" || text == "plus1") {
        out = OctvbBoostRequest::Kind::Plus1;
        return true;
    }
    if (text == "+2" || text == "plus2") {
        out = OctvbBoostRequest::Kind::Plus2;
        return true;
    }
    if (text == "until" || text == "until_mhz" || text == "until-mhz") {
        out = OctvbBoostRequest::Kind::UntilMhz;
        return true;
    }
    errorOut = "Invalid --kind value (expected plus1, +1, plus2, +2, or until_mhz): " + text;
    return false;
}

bool parseOcmbLimits(const R9CliOptions &opts,
                     OcmbLimits &out,
                     std::string &errorOut) {
    out = OcmbLimits();
    std::uint64_t maxPolls = out.maxBusyPolls;
    std::uint64_t pollDelayUs = out.pollDelayUs;
    if (!opts.getUInt64("--max-polls", maxPolls, errorOut, 1000000u, false, out.maxBusyPolls)) {
        return false;
    }
    if (maxPolls == 0u) {
        errorOut = "--max-polls must be at least 1";
        return false;
    }
    if (!opts.getUInt64("--poll-delay-us", pollDelayUs, errorOut, 1000000u, false, out.pollDelayUs)) {
        return false;
    }
    out.maxBusyPolls = static_cast<unsigned>(maxPolls);
    out.pollDelayUs = static_cast<std::uint32_t>(pollDelayUs);
    return true;
}

bool parseIntList(const std::string &text,
                  const std::string &optName,
                  int minVal,
                  int maxVal,
                  std::size_t maxItems,
                  std::vector<int> &out,
                  std::string &errorOut) {
    out.clear();
    const std::vector<std::string> parts = splitByChar(text, ',');
    if (parts.empty() || parts.size() > maxItems) {
        errorOut = "Invalid item count for " + optName;
        return false;
    }
    out.reserve(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string item = trimCopy(parts[i]);
        std::int64_t v = 0;
        if (!R9CliOptions::parseInt64(item, v, minVal, maxVal)) {
            errorOut = "Invalid integer in " + optName + ": " + item;
            return false;
        }
        out.push_back(static_cast<int>(v));
    }
    return true;
}

bool parseUInt32List(const std::string &text,
                     const std::string &optName,
                     std::size_t maxItems,
                     std::vector<std::uint32_t> &out,
                     std::string &errorOut) {
    out.clear();
    const std::vector<std::string> parts = splitByChar(text, ',');
    if (parts.empty() || parts.size() > maxItems) {
        errorOut = "Invalid item count for " + optName;
        return false;
    }
    out.reserve(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string item = trimCopy(parts[i]);
        std::uint64_t v = 0;
        if (!R9CliOptions::parseUInt64(item, v, 0xffffffffu)) {
            errorOut = "Invalid unsigned integer in " + optName + ": " + item;
            return false;
        }
        out.push_back(static_cast<std::uint32_t>(v));
    }
    return true;
}

bool parseDoubleList(const std::string &text,
                     const std::string &optName,
                     double minVal,
                     double maxVal,
                     std::size_t maxItems,
                     std::vector<double> &out,
                     std::string &errorOut) {
    out.clear();
    const std::vector<std::string> parts = splitByChar(text, ',');
    if (parts.empty() || parts.size() > maxItems) {
        errorOut = "Invalid item count for " + optName;
        return false;
    }
    out.reserve(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string item = trimCopy(parts[i]);
        double v = 0.0;
        if (!R9CliOptions::parseDouble(item, v, minVal, maxVal)) {
            errorOut = "Invalid floating-point value in " + optName + ": " + item;
            return false;
        }
        out.push_back(v);
    }
    return true;
}

bool parseCoreIdAlias(const R9CliOptions &opts,
                      std::vector<std::uint32_t> &out,
                      std::string &errorOut) {
    out.clear();
    const bool hasNvl = opts.hasValue("--nvl-core-ids");
    const bool hasCore = opts.hasValue("--core-ids");
    if (hasNvl && hasCore) {
        errorOut = "Conflicting options: --nvl-core-ids and --core-ids";
        return false;
    }
    if (hasNvl) {
        return parseUInt32List(opts.getString("--nvl-core-ids"), "--nvl-core-ids", 128u, out, errorOut);
    }
    if (hasCore) {
        return parseUInt32List(opts.getString("--core-ids"), "--core-ids", 128u, out, errorOut);
    }
    return true;
}

// Parses semicolon-separated OCTVB rows:
//   tempA:binsA:tempB              (binsB=0, index=auto)
//   tempA:binsA:tempB:binsB        (index=auto)
//   index:tempA:binsA:tempB:binsB  (explicit index)
bool parseOctvbRows(const std::string &text,
                    S05IntelGen gen,
                    int computeUnit,
                    std::vector<OctvbEntry> &out,
                    std::string &errorOut) {
    out.clear();
    const std::vector<std::string> rowTexts = splitByChar(text, ';');
    if (rowTexts.empty() || rowTexts.size() > 10u) {
        errorOut = "Expected 1..10 rows for --rows";
        return false;
    }
    out.reserve(rowTexts.size());
    for (std::size_t i = 0; i < rowTexts.size(); ++i) {
        const std::string rowStr = trimCopy(rowTexts[i]);
        const std::vector<std::string> cols = splitByChar(rowStr, ':');
        if (cols.size() < 3u || cols.size() > 5u) {
            errorOut = "Invalid --rows entry (expected tempA:binsA:tempB[:binsB] or index:tempA:binsA:tempB:binsB): " + rowStr;
            return false;
        }
        std::vector<int> vals;
        vals.reserve(cols.size());
        for (std::size_t j = 0; j < cols.size(); ++j) {
            std::int64_t v = 0;
            if (!R9CliOptions::parseInt64(trimCopy(cols[j]), v, 0, 255)) {
                errorOut = "Invalid integer in --rows entry: " + rowStr;
                return false;
            }
            vals.push_back(static_cast<int>(v));
        }
        OctvbEntry e;
        e.computeUnit = computeUnit;
        const bool zeroBased = (gen == S05IntelGen::NovaLake || gen == S05IntelGen::ArrowLake);
        if (vals.size() == 3u) {
            e.index = zeroBased ? static_cast<int>(i) : static_cast<int>(i + 1u);
            e.tempA = vals[0];
            e.binsA = vals[1];
            e.tempB = vals[2];
            e.binsB = 0;
        } else if (vals.size() == 4u) {
            e.index = zeroBased ? static_cast<int>(i) : static_cast<int>(i + 1u);
            e.tempA = vals[0];
            e.binsA = vals[1];
            e.tempB = vals[2];
            e.binsB = vals[3];
        } else {
            e.index = vals[0];
            e.tempA = vals[1];
            e.binsA = vals[2];
            e.tempB = vals[3];
            e.binsB = vals[4];
        }
        out.push_back(e);
    }
    return true;
}

// Parses semicolon-separated VF points:
//   ratio:offsetMv            (pointIndex = i + 1)
//   pointIndex:ratio:offsetMv (explicit pointIndex 0..15)
bool parseVfPointsArg(const std::string &text,
                      std::vector<VfPointEntry> &out,
                      std::string &errorOut) {
    out.clear();
    const std::vector<std::string> rowTexts = splitByChar(text, ';');
    if (rowTexts.empty() || rowTexts.size() > 16u) {
        errorOut = "Expected 1..16 entries for --vf-points";
        return false;
    }
    out.reserve(rowTexts.size());
    for (std::size_t i = 0; i < rowTexts.size(); ++i) {
        const std::string rowStr = trimCopy(rowTexts[i]);
        const std::vector<std::string> cols = splitByChar(rowStr, ':');
        if (cols.size() != 2u && cols.size() != 3u) {
            errorOut = "Invalid --vf-points entry (expected ratio:offsetMv or pointIndex:ratio:offsetMv): " + rowStr;
            return false;
        }
        VfPointEntry e;
        if (cols.size() == 2u) {
            std::int64_t ratio = 0;
            std::int64_t off = 0;
            if (!R9CliOptions::parseInt64(trimCopy(cols[0]), ratio, 1, 120) ||
                !R9CliOptions::parseInt64(trimCopy(cols[1]), off, -1000, 1000)) {
                errorOut = "Out-of-range --vf-points entry: " + rowStr;
                return false;
            }
            e.pointIndex = static_cast<int>(i + 1u);
            e.ratio = static_cast<int>(ratio);
            e.offsetMv = static_cast<int>(off);
        } else {
            std::int64_t pt = 0;
            std::int64_t ratio = 0;
            std::int64_t off = 0;
            if (!R9CliOptions::parseInt64(trimCopy(cols[0]), pt, 0, 15) ||
                !R9CliOptions::parseInt64(trimCopy(cols[1]), ratio, 1, 120) ||
                !R9CliOptions::parseInt64(trimCopy(cols[2]), off, -1000, 1000)) {
                errorOut = "Out-of-range --vf-points entry: " + rowStr;
                return false;
            }
            e.pointIndex = static_cast<int>(pt);
            e.ratio = static_cast<int>(ratio);
            e.offsetMv = static_cast<int>(off);
        }
        out.push_back(e);
    }
    return true;
}

std::vector<int> unpackOctetRatios(std::uint64_t raw) {
    std::vector<int> out(8u, 0);
    for (std::size_t i = 0; i < 8u; ++i) {
        out[i] = static_cast<int>((raw >> (i * 8u)) & 0xffu);
    }
    return out;
}

std::uint64_t packOctetRatios(const std::vector<int> &ratios) {
    std::uint64_t out = 0u;
    const std::size_t n = std::min<std::size_t>(ratios.size(), 8u);
    for (std::size_t i = 0; i < n; ++i) {
        out |= (static_cast<std::uint64_t>(ratios[i] & 0xff) << (i * 8u));
    }
    return out;
}

std::string serializeIntVector(const std::vector<int> &vals) {
    std::vector<std::string> items;
    items.reserve(vals.size());
    for (std::size_t i = 0; i < vals.size(); ++i) {
        items.push_back(number(static_cast<double>(vals[i])));
    }
    return array(items);
}

std::string serializeOctvbEntries(const std::vector<OctvbEntry> &entries) {
    std::vector<std::string> items;
    items.reserve(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const OctvbEntry &e = entries[i];
        items.push_back(object({
            {"index", number(static_cast<double>(e.index))},
            {"ratio", number(static_cast<double>(e.ratio))},
            {"temp_a", number(static_cast<double>(e.tempA))},
            {"bins_a", number(static_cast<double>(e.binsA))},
            {"temp_b", number(static_cast<double>(e.tempB))},
            {"bins_b", number(static_cast<double>(e.binsB))},
            {"is_atom_cluster", boolean(e.isAtomCluster)},
            {"compute_unit", number(static_cast<double>(e.computeUnit))}
        }));
    }
    return array(items);
}

std::string serializeVfPoints(const std::vector<VfPointEntry> &points) {
    std::vector<std::string> items;
    items.reserve(points.size());
    for (std::size_t i = 0; i < points.size(); ++i) {
        const VfPointEntry &p = points[i];
        items.push_back(object({
            {"point_index", number(static_cast<double>(p.pointIndex))},
            {"ratio", number(static_cast<double>(p.ratio))},
            {"offset_mv", number(static_cast<double>(p.offsetMv))},
            {"raw_lo32", quote(r9HexString(p.rawLo32, 4u))}
        }));
    }
    return array(items);
}

std::string serializeVfCurveSamples(const std::vector<VfCurveSample> &samples) {
    std::vector<std::string> items;
    items.reserve(samples.size());
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const VfCurveSample &s = samples[i];
        items.push_back(object({
            {"core_index", number(static_cast<double>(s.coreIndex))},
            {"ratio", number(static_cast<double>(s.ratio))},
            {"freq_mhz", number(static_cast<double>(s.freqMhz))},
            {"volt_mv", number(static_cast<double>(s.voltMv))}
        }));
    }
    return array(items);
}

std::string serializeLaunchDecision(const S05LaunchDecision &d) {
    return object({
        {"error", number(static_cast<double>(d.error))},
        {"opened", boolean(d.opened)},
        {"opened_secondary_ring", boolean(d.openedSecondaryRing)},
        {"primary_window", quote(d.primaryWindow)},
        {"secondary_window", quote(d.secondaryWindow)},
        {"dialog_title", quote(d.dialogTitle)},
        {"dialog_message", quote(d.dialogMessage)},
        {"octvb_support_checked", boolean(d.octvbSupportChecked)},
        {"nvl_mem_cfg_allocated", boolean(d.nvlMemCfgAllocated)},
        {"uses_nvl_adc", boolean(d.usesNvlAdc)},
        {"slot_dispatch_count", number(static_cast<double>(d.slotDispatchCount))}
    });
}

std::string serializeOcGateStatus(const OcGateStatus &g) {
    return object({
        {"oc_lock", boolean(g.ocLock)},
        {"oc_enable", boolean(g.ocEnable)},
        {"oc_enable_source", quote(g.ocEnableSource)},
        {"oc_bins", number(static_cast<double>(g.ocBins))},
        {"ocmb_caps", quote(r9HexString(g.ocmbCapsRaw, 4u))},
        {"capid0b_valid", boolean(g.capid0bValid)},
        {"oc_optin", boolean(g.ocOptIn)},
        {"ok", boolean(g.ok)},
        {"warning_text", quote(g.warningText)}
    });
}

std::string serializeBoardPanelFields(const std::vector<BoardPanelField> &fields) {
    std::vector<std::string> items;
    items.reserve(fields.size());
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const BoardPanelField &f = fields[i];
        items.push_back(object({
            {"control", quote(f.control)},
            {"label", quote(f.label)},
            {"raw", quote(f.raw)},
            {"display", quote(f.display)},
            {"visible", boolean(f.visible)}
        }));
    }
    return array(items);
}

int emitBoardPanelCaptureResult(std::ostream &out,
                                const std::string &command,
                                const std::string &subcommand,
                                const std::string &capturePath,
                                const std::string &expectedPrefix,
                                const std::map<std::string, std::string> *edits) {
    std::string jsonText;
    std::string ioErr;
    const int readRc = r9ReadCaptureFileText(capturePath, jsonText, ioErr);
    if (readRc != 0) {
        return r9EmitEnvelope(out, command, 3, readRc, ioErr, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    const BoardPanelResult res = (edits && !edits->empty())
                                     ? core::simulateBoardPanelEdit(jsonText, *edits)
                                     : core::decodeBoardPanelCapture(jsonText);
    if (res.error != 0) {
        return r9EmitEnvelope(out, command, 3, res.error,
                              res.detail.empty() ? r9ErrnoMessage(res.error) : res.detail, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"board", quote(res.board)},
            {"action", quote(res.action)}
        });
    }

    if (!expectedPrefix.empty() &&
        res.action.compare(0, expectedPrefix.size(), expectedPrefix) != 0) {
        return r9EmitEnvelope(out, command, 3, -EINVAL,
                              "Capture action '" + res.action + "' does not match expected '" + expectedPrefix + "*'", {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"board", quote(res.board)},
            {"action", quote(res.action)}
        });
    }

    const Fields data = {
        {"subcommand", quote(subcommand)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"board", quote(res.board)},
        {"panel", quote(res.panel)},
        {"action", quote(res.action)},
        {"detail", quote(res.detail)},
        {"pci_vendor", quote(r9HexString(res.pciVendor, 2u))},
        {"fields", serializeBoardPanelFields(res.fields)}
    };
    return r9EmitEnvelope(out, command, 0, 0, "", data);
}

// Read-only in-memory R8LowLevelBus for offline OC-gate register JSON captures.
class OfflineMsrClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return 0u; }
    int delayUs(std::uint32_t) override { return 0; }
};

class OfflineOcGateBus final : public R8LowLevelBus {
public:
    std::uint64_t msr194 = 0u;
    std::uint64_t msr195 = 0u;
    OfflineMsrClock clk;

    int checkpoint() const override { return 0; }
    R8Clock &clock() override { return clk; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0u; return -EOPNOTSUPP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return -EOPNOTSUPP; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0u; return -EOPNOTSUPP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return -EOPNOTSUPP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0u; return -EOPNOTSUPP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return -EOPNOTSUPP; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override { out = 0u; return -EOPNOTSUPP; }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { return -EOPNOTSUPP; }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return -EOPNOTSUPP; }
    core::CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override {
        core::CpuIdReply r;
        r.error = -EOPNOTSUPP;
        return r;
    }
    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        if (reg == kMsrFlexRatio) {
            out = msr194;
            return 0;
        }
        if (reg == kMsrOcOptIn) {
            out = msr195;
            return 0;
        }
        out = 0u;
        return -ENOENT;
    }
};

bool parseJsonU64(const core::capture_json::Json &v, std::uint64_t &out) {
    using core::capture_json::Json;
    if (v.kind == Json::String) {
        return R9CliOptions::parseUInt64(v.text, out);
    }
    if (v.kind == Json::Number) {
        return R9CliOptions::parseUInt64(v.text, out);
    }
    return false;
}

bool requireIntelLiveHostOrEmit(std::ostream &out,
                                const std::string &cmd,
                                const std::string &sub,
                                const R9LiveTransportBundle &bundle,
                                int &emitRcOut) {
    emitRcOut = 0;
    std::string vendor;
    const int cpuRc = core::r9RequireIntelLiveHost(bundle, &vendor);
    if (cpuRc != 0) {
        const std::string detail = vendor.empty()
                                       ? std::string("Intel-only command refused on non-Intel host")
                                       : ("Intel-only command refused on non-Intel host (" + vendor + ")");
        Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        };
        if (!vendor.empty()) {
            data.push_back(std::make_pair(std::string("cpu_vendor"), quote(vendor)));
        }
        emitRcOut = r9EmitEnvelope(out, cmd, 3, cpuRc, detail, data);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Subcommand 1: octvb-read
// ---------------------------------------------------------------------------
int handleOctvbRead(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    const std::string cmd = args[0];
    const std::string sub = args[1];

    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--check-support", "--read-bclk", "--read-nvl-trl", "--is-ecore"
    };
    const std::vector<std::string> keys = {
        "--capture", "--gen", "--mode", "--selector", "--cu",
        "--nvl-core-ids", "--core-ids", "--mmio-base",
        "--max-polls", "--poll-delay-us"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    S05IntelGen gen = S05IntelGen::AdlRplRkl;
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
    OcmbLimits limits;
    std::int64_t selector = 0;
    std::int64_t cu = 0;
    std::uint64_t mmioBase = 0u;
    std::vector<std::uint32_t> coreIds;

    if (!parseGenOption(opts, S05IntelGen::AdlRplRkl, gen, err) ||
        !parseModeOption(opts, mode, err) ||
        !parseOcmbLimits(opts, limits, err) ||
        !opts.getInt64("--selector", selector, err, 0, 128, false, 0) ||
        !opts.getInt64("--cu", cu, err, 0, 1, false, 0) ||
        !parseCoreIdAlias(opts, coreIds, err) ||
        !opts.getHex64("--mmio-base", mmioBase, err, ~static_cast<std::uint64_t>(0), false, 0u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--mode")) edits["mode"] = modeName(mode);
        return emitBoardPanelCaptureResult(out, cmd, sub, opts.getString("--capture"),
                                           "s05-octvb", edits.empty() ? nullptr : &edits);
    }

    if (gen == S05IntelGen::NovaLake && selector > 0 &&
        static_cast<std::size_t>(selector) > coreIds.size()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Nova Lake per-core octvb-read requires --nvl-core-ids covering --selector",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int e = (acqRc != 0) ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, cmd, 3, e, err.empty() ? r9ErrnoMessage(e) : err, {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }
    int intelGuardRc = 0;
    if (!requireIntelLiveHostOrEmit(out, cmd, sub, bundle, intelGuardRc)) {
        return intelGuardRc;
    }

    R8LowLevelBus &bus = *bundle.lowLevel;
    bool octvbSupported = true;
    bool supportQueried = false;
    if (opts.hasFlag("--check-support") || gen != S05IntelGen::NovaLake) {
        const int supRc = core::s05ReadOctvbSupport(bus, octvbSupported, limits);
        if (supRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, supRc, r9ErrnoMessage(supRc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
        supportQueried = true;
    }

    const S05LaunchDecision launch = core::s05EvaluateOctvbLaunch(gen, octvbSupported, true);
    std::vector<OctvbEntry> entries;
    const int rc = core::s05ReadOctvb(bus, gen, static_cast<int>(selector), static_cast<int>(cu),
                                      coreIds, entries, limits);
    if (rc != 0) {
        return r9EmitEnvelope(out, cmd, 3, rc, r9ErrnoMessage(rc), {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"gen", quote(genName(gen))},
            {"launch", serializeLaunchDecision(launch)}
        });
    }

    Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"gen", quote(genName(gen))},
        {"mode", quote(modeName(mode))},
        {"selector", number(static_cast<double>(selector))},
        {"compute_unit", number(static_cast<double>(cu))},
        {"octvb_support_queried", boolean(supportQueried)},
        {"octvb_supported", boolean(octvbSupported)},
        {"launch", serializeLaunchDecision(launch)},
        {"entries", serializeOctvbEntries(entries)}
    };

    if (opts.hasFlag("--read-bclk")) {
        double ocmbBclk = 0.0;
        const int brc = core::s05ReadIntelBclkOcmb(bus, ocmbBclk, mode, limits);
        if (brc != 0) {
            return r9EmitEnvelope(out, cmd, 3, brc, r9ErrnoMessage(brc), data);
        }
        data.push_back(std::make_pair(std::string("bclk_ocmb_mhz"), number(ocmbBclk)));
        if (opts.hasValue("--mmio-base")) {
            double socBclk = 100.0;
            const int src = core::s05ReadIntelSocBclk(bus, mmioBase, socBclk);
            if (src != 0) {
                return r9EmitEnvelope(out, cmd, 3, src, r9ErrnoMessage(src), data);
            }
            data.push_back(std::make_pair(std::string("bclk_soc_mhz"), number(socBclk)));
        }
    }

    if (opts.hasFlag("--read-nvl-trl") && gen == S05IntelGen::NovaLake) {
        std::vector<int> ratios;
        std::vector<int> counts;
        const int trc = core::s05GetNvlOcTurboRatioLimits(
            bus, opts.hasFlag("--is-ecore"), static_cast<int>(cu), ratios, counts, limits);
        if (trc != 0) {
            return r9EmitEnvelope(out, cmd, 3, trc, r9ErrnoMessage(trc), data);
        }
        data.push_back(std::make_pair(std::string("nvl_trl_ratios"), serializeIntVector(ratios)));
        data.push_back(std::make_pair(std::string("nvl_trl_core_counts"), serializeIntVector(counts)));
    }

    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// Subcommand 2: octvb-write (REQUIRES --apply in live mode)
// ---------------------------------------------------------------------------
int handleOctvbWrite(const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory) {
    const std::string cmd = args[0];
    const std::string sub = args[1];

    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--arl-global2", "--is-trl",
        "--tvb-clip-enable", "--tvb-clip-disable",
        "--ring-downbin-enable", "--ring-downbin-disable",
        "--volt-opt-enable", "--volt-opt-disable"
    };
    const std::vector<std::string> keys = {
        "--capture", "--gen", "--mode", "--selector", "--cu",
        "--nvl-core-ids", "--core-ids", "--rows",
        "--ids", "--temp-a", "--temp-b", "--bins-a", "--bins-b",
        "--row0-temp-a", "--row0-bins-a", "--row0-temp-b",
        "--max-polls", "--poll-delay-us"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    if ((opts.hasFlag("--tvb-clip-enable") && opts.hasFlag("--tvb-clip-disable")) ||
        (opts.hasFlag("--ring-downbin-enable") && opts.hasFlag("--ring-downbin-disable")) ||
        (opts.hasFlag("--volt-opt-enable") && opts.hasFlag("--volt-opt-disable"))) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting TVB enable/disable flags",
                              {{"subcommand", quote(sub)}});
    }

    S05IntelGen gen = S05IntelGen::AdlRplRkl;
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
    OcmbLimits limits;
    std::int64_t selector = 0;
    std::int64_t cu = 0;
    std::vector<std::uint32_t> coreIds;

    if (!parseGenOption(opts, S05IntelGen::AdlRplRkl, gen, err) ||
        !parseModeOption(opts, mode, err) ||
        !parseOcmbLimits(opts, limits, err) ||
        !opts.getInt64("--selector", selector, err, 0, 128, false, 0) ||
        !opts.getInt64("--cu", cu, err, 0, 1, false, 0) ||
        !parseCoreIdAlias(opts, coreIds, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--mode")) edits["mode"] = modeName(mode);
        if (opts.hasValue("--selector")) edits["selector_idx"] = std::to_string(selector);
        if (opts.hasValue("--cu")) edits["compute_unit"] = std::to_string(cu);
        if (opts.hasValue("--row0-temp-a")) {
            std::int64_t v = 0;
            if (!opts.getInt64("--row0-temp-a", v, err, 0, 255)) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
            }
            edits["row0_tempA"] = std::to_string(v);
        }
        if (opts.hasValue("--row0-bins-a")) {
            std::int64_t v = 0;
            if (!opts.getInt64("--row0-bins-a", v, err, 0, 255)) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
            }
            edits["row0_binsA"] = std::to_string(v);
        }
        if (opts.hasValue("--row0-temp-b")) {
            std::int64_t v = 0;
            if (!opts.getInt64("--row0-temp-b", v, err, 0, 255)) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
            }
            edits["row0_tempB"] = std::to_string(v);
        }
        return emitBoardPanelCaptureResult(out, cmd, sub, opts.getString("--capture"),
                                           "s05-octvb", edits.empty() ? nullptr : &edits);
    }

    // Live hardware write requires explicit --apply BEFORE opening hardware.
    if (r9RequireApplyFlag(opts, "r9-octvb-vf octvb-write", err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }

    const bool doGlobal2 = opts.hasFlag("--arl-global2");
    const bool doRows = opts.hasValue("--rows");
    const bool hasToggles = opts.hasFlag("--tvb-clip-enable") || opts.hasFlag("--tvb-clip-disable") ||
                            opts.hasFlag("--ring-downbin-enable") || opts.hasFlag("--ring-downbin-disable") ||
                            opts.hasFlag("--volt-opt-enable") || opts.hasFlag("--volt-opt-disable");

    if (doGlobal2 && doRows) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Cannot combine --arl-global2 with --rows",
                              {{"subcommand", quote(sub)}});
    }
    if (!doGlobal2 && !doRows && !hasToggles) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "octvb-write requires --rows, --arl-global2, or a TVB control flag",
                              {{"subcommand", quote(sub)}});
    }

    std::vector<OctvbEntry> entries;
    if (doRows) {
        if (!parseOctvbRows(opts.getString("--rows"), gen, static_cast<int>(cu), entries, err)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
        }
        if (gen == S05IntelGen::NovaLake && selector == 0 && entries.size() > 8u) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Nova Lake TRL octvb-write accepts at most 8 rows",
                                  {{"subcommand", quote(sub)}});
        }
        if (gen == S05IntelGen::NovaLake && selector > 0 &&
            static_cast<std::size_t>(selector) > coreIds.size()) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Nova Lake per-core octvb-write requires --nvl-core-ids covering --selector",
                                  {{"subcommand", quote(sub)}});
        }
    }

    std::vector<std::uint32_t> g2Ids;
    std::vector<int> g2BinsA;
    std::vector<int> g2BinsB;
    std::int64_t g2TempA = 0;
    std::int64_t g2TempB = 0;
    if (doGlobal2) {
        if (!opts.hasValue("--ids") || !opts.hasValue("--bins-a") || !opts.hasValue("--bins-b") ||
            !opts.getInt64("--temp-a", g2TempA, err, 0, 255, true) ||
            !opts.getInt64("--temp-b", g2TempB, err, 0, 255, true) ||
            !parseUInt32List(opts.getString("--ids"), "--ids", 32u, g2Ids, err) ||
            !parseIntList(opts.getString("--bins-a"), "--bins-a", 0, 255, 32u, g2BinsA, err) ||
            !parseIntList(opts.getString("--bins-b"), "--bins-b", 0, 255, 32u, g2BinsB, err)) {
            if (err.empty()) err = "--arl-global2 requires --ids, --temp-a, --temp-b, --bins-a, --bins-b";
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
        }
        if (g2BinsA.size() < g2Ids.size() || g2BinsB.size() < g2Ids.size()) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "--bins-a and --bins-b must have at least as many entries as --ids",
                                  {{"subcommand", quote(sub)}});
        }
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int e = (acqRc != 0) ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, cmd, 3, e, err.empty() ? r9ErrnoMessage(e) : err, {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }
    int intelGuardRc = 0;
    if (!requireIntelLiveHostOrEmit(out, cmd, sub, bundle, intelGuardRc)) {
        return intelGuardRc;
    }

    R8LowLevelBus &bus = *bundle.lowLevel;
    std::size_t writtenRows = 0u;

    if (doRows) {
        const int wrc = core::s05WriteOctvb(bus, gen, static_cast<int>(selector), static_cast<int>(cu),
                                            coreIds, entries, mode, limits);
        if (wrc != 0) {
            return r9EmitEnvelope(out, cmd, 3, wrc, r9ErrnoMessage(wrc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"applied", boolean(false)}
            });
        }
        writtenRows = entries.size();
    } else if (doGlobal2) {
        const int wrc = core::s05WriteOctvbArlGlobal2(
            bus, opts.hasFlag("--is-trl"), g2Ids,
            static_cast<int>(g2TempA), static_cast<int>(g2TempB),
            g2BinsA, g2BinsB, mode, limits);
        if (wrc != 0) {
            return r9EmitEnvelope(out, cmd, 3, wrc, r9ErrnoMessage(wrc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"applied", boolean(false)}
            });
        }
        writtenRows = g2Ids.size();
    }

    if (opts.hasFlag("--tvb-clip-enable") || opts.hasFlag("--tvb-clip-disable")) {
        const int trc = core::s05SetTvbClip(bus, opts.hasFlag("--tvb-clip-enable"), limits);
        if (trc != 0) {
            return r9EmitEnvelope(out, cmd, 3, trc, r9ErrnoMessage(trc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
    }
    if (opts.hasFlag("--ring-downbin-enable") || opts.hasFlag("--ring-downbin-disable")) {
        const int trc = core::s05SetRingDownbinDisable(
            bus, opts.hasFlag("--ring-downbin-disable"), mode, limits);
        if (trc != 0) {
            return r9EmitEnvelope(out, cmd, 3, trc, r9ErrnoMessage(trc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
    }
    if (opts.hasFlag("--volt-opt-enable") || opts.hasFlag("--volt-opt-disable")) {
        const int trc = core::s05SetVoltOptDisable(
            bus, opts.hasFlag("--volt-opt-disable"), mode, limits);
        if (trc != 0) {
            return r9EmitEnvelope(out, cmd, 3, trc, r9ErrnoMessage(trc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
    }

    Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"gen", quote(genName(gen))},
        {"mode", quote(modeName(mode))},
        {"selector", number(static_cast<double>(selector))},
        {"compute_unit", number(static_cast<double>(cu))},
        {"arl_global2", boolean(doGlobal2)},
        {"written_rows", number(static_cast<double>(writtenRows))},
        {"entries", serializeOctvbEntries(entries)}
    };
    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// Subcommand 3: octvb-boost (REQUIRES --apply in live mode)
// ---------------------------------------------------------------------------
int handleOctvbBoost(const std::vector<std::string> &args,
                     std::ostream &out,
                     const BackendFactory &factory) {
    const std::string cmd = args[0];
    const std::string sub = args[1];

    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--is-rpl", "--is-ecore"
    };
    const std::vector<std::string> keys = {
        "--capture", "--gen", "--mode", "--kind", "--bclk-mhz", "--target-mhz",
        "--cu", "--selector", "--trl-ratios", "--percore-ratios", "--core-counts",
        "--granular-minus", "--nvl-core-ids", "--core-ids",
        "--max-polls", "--poll-delay-us"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    S05IntelGen gen = S05IntelGen::AdlRplRkl;
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
    OcmbLimits limits;
    OctvbBoostRequest::Kind kind = OctvbBoostRequest::Kind::Plus1;
    std::int64_t cu = 0;
    std::int64_t selector = 0;
    double bclkMhz = 100.0;
    double targetMhz = 0.0;
    std::vector<int> trlRatios;
    std::vector<int> perCoreRatios;
    std::vector<int> coreCounts;
    std::vector<double> granularMinus;
    std::vector<std::uint32_t> nvlCoreIds;

    if (!parseGenOption(opts, S05IntelGen::AdlRplRkl, gen, err) ||
        !parseModeOption(opts, mode, err) ||
        !parseOcmbLimits(opts, limits, err) ||
        !opts.getInt64("--cu", cu, err, 0, 1, false, 0) ||
        !opts.getInt64("--selector", selector, err, 0, 64, false, 0) ||
        !parseCoreIdAlias(opts, nvlCoreIds, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--kind") && !parseBoostKindOption(opts.getString("--kind"), kind, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--bclk-mhz")) {
        if (!opts.getDouble("--bclk-mhz", bclkMhz, err, 0.0, 700.0) ||
            (bclkMhz > 0.0 && bclkMhz < 20.0)) {
            if (err.empty()) err = "--bclk-mhz must be 0 or between 20 and 700";
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
        }
    }
    if (opts.hasValue("--target-mhz") &&
        !opts.getDouble("--target-mhz", targetMhz, err, 0.0, 20000.0)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--trl-ratios") &&
        !parseIntList(opts.getString("--trl-ratios"), "--trl-ratios", 0, 255, 10u, trlRatios, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--percore-ratios") &&
        !parseIntList(opts.getString("--percore-ratios"), "--percore-ratios", 0, 255, 64u, perCoreRatios, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--core-counts") &&
        !parseIntList(opts.getString("--core-counts"), "--core-counts", 0, 255, 8u, coreCounts, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--granular-minus") &&
        !parseDoubleList(opts.getString("--granular-minus"), "--granular-minus", -10000.0, 10000.0, 64u, granularMinus, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--mode")) edits["mode"] = modeName(mode);
        if (opts.hasValue("--kind")) edits["boost_action"] = boostKindName(kind);
        if (opts.hasValue("--target-mhz")) edits["target_mhz"] = opts.getString("--target-mhz");
        if (opts.hasValue("--selector")) edits["selector_idx"] = std::to_string(selector);
        if (opts.hasValue("--cu")) edits["compute_unit"] = std::to_string(cu);
        return emitBoardPanelCaptureResult(out, cmd, sub, opts.getString("--capture"),
                                           "s05-octvb", edits.empty() ? nullptr : &edits);
    }

    // Live octvb-boost writes boosted TRL ratios and OCTVB entries -> requires --apply!
    if (r9RequireApplyFlag(opts, "r9-octvb-vf octvb-boost", err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }

    if (kind == OctvbBoostRequest::Kind::UntilMhz && targetMhz <= 0.0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "octvb-boost --kind until_mhz requires positive --target-mhz",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int e = (acqRc != 0) ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, cmd, 3, e, err.empty() ? r9ErrnoMessage(e) : err, {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }
    int intelGuardRc = 0;
    if (!requireIntelLiveHostOrEmit(out, cmd, sub, bundle, intelGuardRc)) {
        return intelGuardRc;
    }

    R8LowLevelBus &bus = *bundle.lowLevel;
    const bool isEcore = opts.hasFlag("--is-ecore");

    if (!opts.hasValue("--bclk-mhz")) {
        const int brc = core::s05ReadIntelBclkOcmb(bus, bclkMhz, mode, limits);
        if (brc != 0) {
            return r9EmitEnvelope(out, cmd, 3, brc, r9ErrnoMessage(brc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
    }

    if (trlRatios.empty()) {
        if (gen == S05IntelGen::NovaLake) {
            const int trc = core::s05GetNvlOcTurboRatioLimits(
                bus, isEcore, static_cast<int>(cu), trlRatios, coreCounts, limits);
            if (trc != 0) {
                return r9EmitEnvelope(out, cmd, 3, trc, r9ErrnoMessage(trc), {
                    {"subcommand", quote(sub)},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(true)}
                });
            }
        } else {
            std::uint64_t raw1ad = 0u;
            const int rrc = bus.msrRead(0u, kMsrTurboRatioLimit, raw1ad);
            if (rrc != 0) {
                return r9EmitEnvelope(out, cmd, 3, rrc, r9ErrnoMessage(rrc), {
                    {"subcommand", quote(sub)},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(true)}
                });
            }
            trlRatios = unpackOctetRatios(raw1ad);
        }
    } else if (gen == S05IntelGen::NovaLake && coreCounts.empty()) {
        // Preserve live NVL SKU active-core-count buckets even when --trl-ratios is passed explicitly.
        std::vector<int> liveRatios;
        std::vector<int> liveCounts;
        const int trc = core::s05GetNvlOcTurboRatioLimits(
            bus, isEcore, static_cast<int>(cu), liveRatios, liveCounts, limits);
        if (trc != 0) {
            return r9EmitEnvelope(out, cmd, 3, trc, r9ErrnoMessage(trc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
        bool hasLiveCounts = false;
        for (std::size_t i = 0; i < liveCounts.size(); ++i) {
            if (liveCounts[i] > 0) {
                hasLiveCounts = true;
                break;
            }
        }
        if (hasLiveCounts) {
            coreCounts = liveCounts;
        }
    }
    if (perCoreRatios.empty()) {
        perCoreRatios = trlRatios;
    }

    OctvbBoostRequest req;
    req.kind = kind;
    req.bclkMhz = bclkMhz;
    req.targetMhz = targetMhz;
    req.isRpl = opts.hasFlag("--is-rpl");
    req.computeUnit = static_cast<int>(cu);
    req.mode = mode;

    const OctvbBoostPlan plan = core::s05ComputeOctvbBoost(
        gen, trlRatios, perCoreRatios, granularMinus, req);
    if (plan.error != 0) {
        const std::string detail = plan.dialogMessage.empty()
                                       ? r9ErrnoMessage(plan.error)
                                       : plan.dialogMessage;
        return r9EmitEnvelope(out, cmd, 3, plan.error, detail, {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(false)},
            {"gen", quote(genName(gen))},
            {"kind", quote(boostKindName(kind))},
            {"dialog_title", quote(plan.dialogTitle)},
            {"dialog_message", quote(plan.dialogMessage)},
            {"normalized_bclk_mhz", number(plan.normalizedBclkMhz)}
        });
    }

    // Apply boosted turbo ratio limits to hardware.
    if (gen == S05IntelGen::NovaLake) {
        std::vector<int> paddedRatios = plan.newTrlRatios;
        while (paddedRatios.size() < 8u) {
            paddedRatios.push_back(paddedRatios.empty() ? 0 : paddedRatios.back());
        }
        bool hasCounts = false;
        for (std::size_t i = 0; i < coreCounts.size(); ++i) {
            if (coreCounts[i] > 0) {
                hasCounts = true;
                break;
            }
        }
        std::vector<int> paddedCounts = hasCounts ? coreCounts : std::vector<int>();
        for (std::size_t i = paddedCounts.size(); i < 8u; ++i) {
            paddedCounts.push_back(static_cast<int>(i + 1u));
        }
        const int setRc = core::s05SetNvlOcTurboRatioLimits(
            bus, isEcore, static_cast<int>(cu), paddedRatios, paddedCounts, limits);
        if (setRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, setRc, r9ErrnoMessage(setRc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"applied", boolean(false)}
            });
        }
    } else {
        const int w1adRc = bus.msrWrite(0u, kMsrTurboRatioLimit, packOctetRatios(plan.newTrlRatios));
        if (w1adRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, w1adRc, r9ErrnoMessage(w1adRc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"applied", boolean(false)}
            });
        }
    }

    if (!plan.newPerCoreRatios.empty()) {
        const int pcRc = core::s05WritePerCoreRatioLimits(
            bus, gen, static_cast<int>(cu), nvlCoreIds, plan.newPerCoreRatios, mode, limits);
        if (pcRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, pcRc, r9ErrnoMessage(pcRc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"applied", boolean(false)}
            });
        }
    }

    if (!plan.entries.empty()) {
        const int wOctvbRc = core::s05WriteOctvb(
            bus, gen, static_cast<int>(selector), static_cast<int>(cu),
            nvlCoreIds, plan.entries, mode, limits);
        if (wOctvbRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, wOctvbRc, r9ErrnoMessage(wOctvbRc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"applied", boolean(false)}
            });
        }
    }

    const Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"gen", quote(genName(gen))},
        {"mode", quote(modeName(mode))},
        {"kind", quote(boostKindName(kind))},
        {"compute_unit", number(static_cast<double>(cu))},
        {"normalized_bclk_mhz", number(plan.normalizedBclkMhz)},
        {"dialog_title", quote(plan.dialogTitle)},
        {"dialog_message", quote(plan.dialogMessage)},
        {"new_trl_ratios", serializeIntVector(plan.newTrlRatios)},
        {"new_percore_ratios", serializeIntVector(plan.newPerCoreRatios)},
        {"entries", serializeOctvbEntries(plan.entries)}
    };
    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// Subcommand 4: vf-read
// ---------------------------------------------------------------------------
int handleVfRead(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory) {
    const std::string cmd = args[0];
    const std::string sub = args[1];

    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--per-core", "--read-telemetry", "--nvl-adc"
    };
    const std::vector<std::string> keys = {
        "--capture", "--gen", "--mode", "--domain", "--core-or-tile", "--tile",
        "--cpu", "--nvl-core-ids", "--core-ids", "--nvl-adc-mv",
        "--max-polls", "--poll-delay-us"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--core-or-tile") && opts.hasValue("--tile")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --core-or-tile and --tile",
                              {{"subcommand", quote(sub)}});
    }

    S05IntelGen gen = S05IntelGen::AdlRplRkl;
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
    OcmbLimits limits;
    std::int64_t domain = 0;
    std::int64_t coreOrTile = 0;
    std::uint64_t cpu = 0u;
    std::int64_t nvlAdcMv = 0;
    std::vector<std::uint32_t> nvlCoreIds;

    if (!parseGenOption(opts, S05IntelGen::AdlRplRkl, gen, err) ||
        !parseModeOption(opts, mode, err) ||
        !parseOcmbLimits(opts, limits, err) ||
        !opts.getInt64("--domain", domain, err, 0, 31, false, 0) ||
        !opts.getUInt64("--cpu", cpu, err, 65535u, false, 0u) ||
        !opts.getInt64("--nvl-adc-mv", nvlAdcMv, err, 0, 3000, false, 0) ||
        !parseCoreIdAlias(opts, nvlCoreIds, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--core-or-tile")) {
        if (!opts.getInt64("--core-or-tile", coreOrTile, err, 0, 127)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
        }
    } else if (opts.hasValue("--tile")) {
        if (!opts.getInt64("--tile", coreOrTile, err, 0, 1)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
        }
    } else if (opts.hasValue("--cpu")) {
        coreOrTile = static_cast<std::int64_t>(cpu);
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--mode")) edits["mode"] = modeName(mode);
        return emitBoardPanelCaptureResult(out, cmd, sub, opts.getString("--capture"),
                                           "s05-vfpoints-", edits.empty() ? nullptr : &edits);
    }

    const bool perCore = opts.hasFlag("--per-core");
    if (gen == S05IntelGen::NovaLake) {
        if (perCore) {
            if (coreOrTile < 0 || static_cast<std::size_t>(coreOrTile) >= nvlCoreIds.size()) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                      "Nova Lake per-core vf-read requires --nvl-core-ids covering --core-or-tile",
                                      {{"subcommand", quote(sub)}});
            }
        } else {
            if (coreOrTile < 0 || coreOrTile > 1) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                      "Nova Lake tile vf-read requires --core-or-tile / --tile in 0..1",
                                      {{"subcommand", quote(sub)}});
            }
            if (nvlCoreIds.empty()) {
                nvlCoreIds.push_back(0u);
                nvlCoreIds.push_back(1u);
            }
        }
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int e = (acqRc != 0) ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, cmd, 3, e, err.empty() ? r9ErrnoMessage(e) : err, {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }
    int intelGuardRc = 0;
    if (!requireIntelLiveHostOrEmit(out, cmd, sub, bundle, intelGuardRc)) {
        return intelGuardRc;
    }

    R8LowLevelBus &bus = *bundle.lowLevel;
    core::S05HostInfo host;
    (void)core::s05DetectIntelHost(bus, host);
    bool genAutoDetected = false;
    if (!opts.hasValue("--gen") && host.detected) {
        gen = host.detectedGen;
        genAutoDetected = true;
        if (gen == S05IntelGen::NovaLake) {
            if (perCore) {
                if (coreOrTile < 0 || static_cast<std::size_t>(coreOrTile) >= nvlCoreIds.size()) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                          "Nova Lake per-core vf-read requires --nvl-core-ids covering --core-or-tile",
                                          {{"subcommand", quote(sub)}});
                }
            } else {
                if (coreOrTile < 0 || coreOrTile > 1) {
                    return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                          "Nova Lake tile vf-read requires --core-or-tile / --tile in 0..1",
                                          {{"subcommand", quote(sub)}});
                }
                if (nvlCoreIds.empty()) {
                    nvlCoreIds.push_back(0u);
                    nvlCoreIds.push_back(1u);
                }
            }
        }
    }

    std::vector<VfPointEntry> points;
    core::VfPointsReadDiag diag;
    const int rc = core::s05ReadVfPoints(
        bus, gen, static_cast<int>(domain), static_cast<int>(coreOrTile),
        perCore, nvlCoreIds, points, mode, limits, &diag);
    if (rc != 0) {
        return r9EmitEnvelope(out, cmd, 3, rc, r9ErrnoMessage(rc), {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)}
        });
    }

    const std::string stopStatusHex = r9HexString(diag.stopOcmbStatus, 1u);
    const std::string stopStatusName = core::s05OcmbStatusName(diag.stopOcmbStatus);

    Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"gen", quote(genName(gen))},
        {"gen_auto_detected", boolean(genAutoDetected)},
        {"platform", quote(host.platformTag)},
        {"mode", quote(modeName(mode))},
        {"domain", number(static_cast<double>(domain))},
        {"core_or_tile", number(static_cast<double>(coreOrTile))},
        {"per_core", boolean(perCore)},
        {"vf_points_supported", boolean(diag.vfCurveSupported)},
        {"stop_ocmb_status", quote(stopStatusHex)},
        {"stop_ocmb_status_name", quote(stopStatusName)},
        {"points", serializeVfPoints(points)}
    };

    if (diag.hasDomainTargetFallback) {
        data.push_back(std::make_pair(std::string("domain_target"), object({
            {"ratio", number(static_cast<double>(diag.domainTargetRatio))},
            {"override_mode", boolean(diag.domainTargetOverrideMode)},
            {"volt_mv", number(static_cast<double>(diag.domainTargetVoltMv))},
            {"raw_lo32", quote(r9HexString(diag.domainTargetRawLo32, 4u))}
        })));
    }

    if (!diag.vfCurveSupported) {
        std::string note = "Per-point V/F curve table is unsupported by this CPU/firmware (OCMB 0x10 param2=1 returned " +
                           stopStatusHex + " " + stopStatusName + ")";
        if (diag.hasDomainTargetFallback) {
            note += "; domain-level OCMB 0x10 target (param2=0) is reported in domain_target.";
        } else {
            note += ".";
        }
        data.push_back(std::make_pair(std::string("note"), quote(note)));
    }

    if (opts.hasFlag("--read-telemetry")) {
        double freqMhz = 0.0;
        int voltMv = 0;
        bool usedMsr196 = false;
        const int trc = core::s05ReadVfUpdateTelemetry(
            bus, gen, static_cast<unsigned>(cpu), opts.hasFlag("--nvl-adc"),
            static_cast<int>(nvlAdcMv), freqMhz, voltMv, usedMsr196);
        if (trc != 0) {
            return r9EmitEnvelope(out, cmd, 3, trc, r9ErrnoMessage(trc), data);
        }
        data.push_back(std::make_pair(std::string("telemetry"), object({
            {"freq_mhz", number(freqMhz)},
            {"volt_mv", number(static_cast<double>(voltMv))},
            {"used_msr196", boolean(usedMsr196)}
        })));
    }

    if (!diag.vfCurveSupported) {
        const std::string detail = "Per-point V/F curve unsupported on this platform (OCMB " +
                                   stopStatusHex + " " + stopStatusName + ")";
        return r9EmitEnvelope(out, cmd, 3, -ENOTSUP, detail, data);
    }

    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// Subcommand 5: vf-write (REQUIRES --apply in live mode)
// ---------------------------------------------------------------------------
int handleVfWrite(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string cmd = args[0];
    const std::string sub = args[1];

    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--per-core", "--legacy-ring-writer"
    };
    const std::vector<std::string> keys = {
        "--capture", "--gen", "--mode", "--domain", "--core-or-tile", "--tile",
        "--core-idx", "--cpu", "--row", "--point-idx", "--offset-mv", "--drag-delta-mv",
        "--nvl-core-ids", "--core-ids", "--nvl-cid0",
        "--max-polls", "--poll-delay-us"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--row") && opts.hasValue("--point-idx")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --row and --point-idx",
                              {{"subcommand", quote(sub)}});
    }

    S05IntelGen gen = S05IntelGen::AdlRplRkl;
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
    OcmbLimits limits;
    std::int64_t domain = 0;
    std::int64_t coreOrTile = 0;
    std::int64_t row = 0;
    std::int64_t offsetMv = 0;
    std::int64_t dragDeltaMv = 0;
    std::uint64_t nvlCid0 = 0u;
    std::vector<std::uint32_t> nvlCoreIds;

    if (!parseGenOption(opts, S05IntelGen::AdlRplRkl, gen, err) ||
        !parseModeOption(opts, mode, err) ||
        !parseOcmbLimits(opts, limits, err) ||
        !opts.getInt64("--domain", domain, err, 0, 31, false, 0) ||
        !opts.getInt64("--drag-delta-mv", dragDeltaMv, err, -500, 500, false, 0) ||
        !opts.getUInt64("--nvl-cid0", nvlCid0, err, 0x1fffu, false, 0u) ||
        !parseCoreIdAlias(opts, nvlCoreIds, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }

    const bool hasRow = opts.hasValue("--row") || opts.hasValue("--point-idx");
    if (opts.hasValue("--row") && !opts.getInt64("--row", row, err, 0, 15)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--point-idx") && !opts.getInt64("--point-idx", row, err, 0, 15)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--offset-mv") && !opts.getInt64("--offset-mv", offsetMv, err, -2000, 2000)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    const int targetAliasCount = (opts.hasValue("--core-or-tile") ? 1 : 0) +
                                 (opts.hasValue("--tile") ? 1 : 0) +
                                 (opts.hasValue("--core-idx") ? 1 : 0) +
                                 (opts.hasValue("--cpu") ? 1 : 0);
    if (targetAliasCount > 1) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: specify at most one of --core-or-tile, --tile, --core-idx, --cpu",
                              {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--core-or-tile")) {
        if (!opts.getInt64("--core-or-tile", coreOrTile, err, -1, 127)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
        }
    } else if (opts.hasValue("--tile")) {
        if (!opts.getInt64("--tile", coreOrTile, err, 0, 1)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
        }
    } else if (opts.hasValue("--core-idx")) {
        if (!opts.getInt64("--core-idx", coreOrTile, err, 0, 127)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
        }
    } else if (opts.hasValue("--cpu")) {
        if (!opts.getInt64("--cpu", coreOrTile, err, 0, 65535)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
        }
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--mode")) edits["mode"] = modeName(mode);
        if (opts.hasValue("--row")) edits["selected_row"] = std::to_string(row);
        if (opts.hasValue("--point-idx")) edits["point_idx"] = std::to_string(row);
        if (opts.hasValue("--offset-mv")) edits["offset_mv"] = std::to_string(offsetMv);
        if (opts.hasValue("--drag-delta-mv")) edits["drag_delta_mv"] = std::to_string(dragDeltaMv);
        if (opts.hasValue("--tile")) edits["tile"] = opts.getString("--tile");
        if (opts.hasValue("--core-idx")) edits["core_idx"] = opts.getString("--core-idx");
        return emitBoardPanelCaptureResult(out, cmd, sub, opts.getString("--capture"),
                                           "s05-vfpoints-", edits.empty() ? nullptr : &edits);
    }

    // Live VF offset write requires explicit --apply BEFORE opening hardware.
    if (r9RequireApplyFlag(opts, "r9-octvb-vf vf-write", err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }

    if (!hasRow) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Missing required option: --row (or --point-idx)",
                              {{"subcommand", quote(sub)}});
    }
    if (!opts.hasValue("--offset-mv")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Missing required option: --offset-mv",
                              {{"subcommand", quote(sub)}});
    }

    const int maxRow = (gen == S05IntelGen::NovaLake) ? 15 : 14;
    if (row < 0 || row > maxRow) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "VF point row out of range for selected generation",
                              {{"subcommand", quote(sub)}});
    }

    const int effectiveMv = static_cast<int>(offsetMv + dragDeltaMv);
    const bool perCore = opts.hasFlag("--per-core");
    const bool legacyRingWriter = opts.hasFlag("--legacy-ring-writer");

    VfCodecVariant codec = VfCodecVariant::SafeExact;
    if (mode == S05ExecutionMode::FaithfulElfReplay) {
        if (legacyRingWriter || (!perCore && domain == 2)) {
            codec = VfCodecVariant::ElfRoundingWithSub1;
        } else if (!perCore && domain == 0 && gen != S05IntelGen::ArrowLake && gen != S05IntelGen::NovaLake) {
            codec = VfCodecVariant::ElfLegacyCoreTrunc;
        } else {
            codec = VfCodecVariant::ElfRoundingWithCallerP1;
        }
    }
    std::uint32_t previewLo32 = 0u;
    if (core::s05EncodeVfOffsetLo32(effectiveMv, codec, previewLo32) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -ERANGE,
                              "VF offset mV out of S11.0.10 encodable range",
                              {{"subcommand", quote(sub)}});
    }

    if (gen == S05IntelGen::NovaLake && !legacyRingWriter) {
        if (perCore) {
            if (coreOrTile < 0 || static_cast<std::size_t>(coreOrTile) >= nvlCoreIds.size()) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                      "Nova Lake per-core vf-write requires --nvl-core-ids covering --core-or-tile",
                                      {{"subcommand", quote(sub)}});
            }
        } else {
            if (coreOrTile < -1 || coreOrTile > 1) {
                return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                      "Nova Lake tile vf-write requires --core-or-tile in -1..1",
                                      {{"subcommand", quote(sub)}});
            }
            if (nvlCoreIds.empty()) {
                nvlCoreIds.push_back(static_cast<std::uint32_t>(nvlCid0));
                nvlCoreIds.push_back(static_cast<std::uint32_t>(nvlCid0 + 1u));
            }
        }
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int e = (acqRc != 0) ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, cmd, 3, e, err.empty() ? r9ErrnoMessage(e) : err, {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }
    int intelGuardRc = 0;
    if (!requireIntelLiveHostOrEmit(out, cmd, sub, bundle, intelGuardRc)) {
        return intelGuardRc;
    }

    R8LowLevelBus &bus = *bundle.lowLevel;
    const int wrc = legacyRingWriter
                        ? core::s05WriteVfPointOffsetRingLegacy(
                              bus, gen, static_cast<int>(row), effectiveMv,
                              static_cast<std::uint32_t>(nvlCid0), mode, limits)
                        : core::s05WriteVfPointOffset(
                              bus, gen, static_cast<int>(domain), static_cast<int>(coreOrTile),
                              perCore, static_cast<int>(row), effectiveMv,
                              nvlCoreIds, mode, limits);
    if (wrc != 0) {
        return r9EmitEnvelope(out, cmd, 3, wrc, r9ErrnoMessage(wrc), {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(false)}
        });
    }

    const Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(true)},
        {"gen", quote(genName(gen))},
        {"mode", quote(modeName(mode))},
        {"domain", number(static_cast<double>(legacyRingWriter ? 2 : domain))},
        {"core_or_tile", number(static_cast<double>(coreOrTile))},
        {"per_core", boolean(perCore)},
        {"legacy_ring_writer", boolean(legacyRingWriter)},
        {"row", number(static_cast<double>(row))},
        {"offset_mv", number(static_cast<double>(effectiveMv))},
        {"encoded_lo32", quote(r9HexString(previewLo32, 4u))}
    };
    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// Subcommand 6: diesense-propose
// ---------------------------------------------------------------------------
int handleDieSensePropose(const std::vector<std::string> &args,
                          std::ostream &out,
                          const BackendFactory &factory) {
    const std::string cmd = args[0];
    const std::string sub = args[1];

    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {
        "--capture", "--gen", "--mode", "--domain", "--core-or-tile",
        "--nvl-core-ids", "--core-ids", "--vf-points",
        "--llc-level", "--ac-ll-mohm", "--dc-ll-mohm",
        "--row", "--target-mv", "--max-polls", "--poll-delay-us"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    S05IntelGen gen = S05IntelGen::AdlRplRkl;
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
    OcmbLimits limits;
    std::int64_t domain = 0;
    std::int64_t coreOrTile = 0;
    std::int64_t llcLevel = 4;
    std::int64_t row = 0;
    std::int64_t targetMv = 1250;
    double acLlMohm = 0.0;
    double dcLlMohm = 0.0;
    std::vector<std::uint32_t> nvlCoreIds;

    if (!parseGenOption(opts, S05IntelGen::AdlRplRkl, gen, err) ||
        !parseModeOption(opts, mode, err) ||
        !parseOcmbLimits(opts, limits, err) ||
        !opts.getInt64("--domain", domain, err, 0, 31, false, 0) ||
        !opts.getInt64("--core-or-tile", coreOrTile, err, 0, 127, false, 0) ||
        !parseCoreIdAlias(opts, nvlCoreIds, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--llc-level") && !opts.getInt64("--llc-level", llcLevel, err, 1, 8)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--row") && !opts.getInt64("--row", row, err, 0, 15)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--target-mv") && !opts.getInt64("--target-mv", targetMv, err, 400, 2000)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--ac-ll-mohm") && !opts.getDouble("--ac-ll-mohm", acLlMohm, err, 0.0, 100.0)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--dc-ll-mohm") && !opts.getDouble("--dc-ll-mohm", dcLlMohm, err, 0.0, 100.0)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--llc-level")) edits["llc_level"] = std::to_string(llcLevel);
        if (opts.hasValue("--row")) edits["selected_row"] = std::to_string(row);
        if (opts.hasValue("--target-mv")) edits["target_diesense_mv"] = std::to_string(targetMv);
        return emitBoardPanelCaptureResult(out, cmd, sub, opts.getString("--capture"),
                                           "s05-target-diesense-propose",
                                           edits.empty() ? nullptr : &edits);
    }

    if (!opts.hasValue("--llc-level") || !opts.hasValue("--row") || !opts.hasValue("--target-mv")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "diesense-propose requires --llc-level, --row, and --target-mv",
                              {{"subcommand", quote(sub)}});
    }

    double vrmLlMohm = 0.0;
    if (!core::s05LookupLlcLoadlineMohm(static_cast<int>(llcLevel), vrmLlMohm)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Invalid --llc-level (expected 1..8)",
                              {{"subcommand", quote(sub)}});
    }

    std::vector<VfPointEntry> currentPoints;
    core::DieSenseModelParams dsModel;
    bool offline = false;
    bool hwAccessed = false;

    if (opts.hasValue("--vf-points")) {
        if (!opts.hasValue("--ac-ll-mohm") || !opts.hasValue("--dc-ll-mohm")) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "Offline --vf-points mode requires --ac-ll-mohm and --dc-ll-mohm",
                                  {{"subcommand", quote(sub)}});
        }
        if (!parseVfPointsArg(opts.getString("--vf-points"), currentPoints, err)) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
        }
        if (static_cast<std::size_t>(row) >= currentPoints.size()) {
            return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                                  "--row out of range for --vf-points",
                                  {{"subcommand", quote(sub)}});
        }
        offline = true;
        hwAccessed = false;
    } else {
        if (gen == S05IntelGen::NovaLake && nvlCoreIds.empty()) {
            nvlCoreIds.push_back(0u);
            nvlCoreIds.push_back(1u);
        }
        R9CliLazyHardware lazyHw(factory);
        R9LiveTransportBundle bundle;
        const int acqRc = lazyHw.acquire(bundle, &err);
        if (acqRc != 0 || !bundle.hasLowLevel()) {
            const int e = (acqRc != 0) ? acqRc : -ENODEV;
            return r9EmitEnvelope(out, cmd, 3, e, err.empty() ? r9ErrnoMessage(e) : err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        int intelGuardRc = 0;
        if (!requireIntelLiveHostOrEmit(out, cmd, sub, bundle, intelGuardRc)) {
            return intelGuardRc;
        }
        hwAccessed = true;
        R8LowLevelBus &bus = *bundle.lowLevel;

        const int vrc = core::s05ReadVfPoints(
            bus, gen, static_cast<int>(domain), static_cast<int>(coreOrTile),
            false, nvlCoreIds, currentPoints, mode, limits);
        if (vrc != 0) {
            return r9EmitEnvelope(out, cmd, 3, vrc, r9ErrnoMessage(vrc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
        if (!opts.hasValue("--ac-ll-mohm") || !opts.hasValue("--dc-ll-mohm")) {
            double liveAc = 0.0;
            double liveDc = 0.0;
            const int llRc = core::s05ReadAcDcLoadlineMohm(bus, liveAc, liveDc);
            if (llRc != 0) {
                return r9EmitEnvelope(out, cmd, 3, llRc, r9ErrnoMessage(llRc), {
                    {"subcommand", quote(sub)},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(true)}
                });
            }
            if (!opts.hasValue("--ac-ll-mohm")) acLlMohm = liveAc;
            if (!opts.hasValue("--dc-ll-mohm")) dcLlMohm = liveDc;
        }
        if (gen == S05IntelGen::NovaLake) {
            std::vector<int> liveRatios;
            std::vector<int> liveCounts;
            if (core::s05GetNvlOcTurboRatioLimits(bus, false, 0, liveRatios, liveCounts, limits) == 0) {
                for (std::size_t i = 0; i < liveRatios.size(); ++i) {
                    if (liveRatios[i] > 0) {
                        dsModel.trlRatios = liveRatios;
                        break;
                    }
                }
            }
        } else {
            std::uint64_t raw1ad = 0u;
            if (bus.msrRead(0u, kMsrTurboRatioLimit, raw1ad) == 0 && raw1ad != 0u) {
                dsModel.trlRatios = unpackOctetRatios(raw1ad);
            }
        }
    }

    std::vector<DieSenseProposalRow> proposal;
    const int prc = core::s05ComputeDieSenseProposal(
        currentPoints, static_cast<int>(llcLevel), acLlMohm, dcLlMohm,
        static_cast<int>(row), static_cast<int>(targetMv), proposal, &dsModel);
    if (prc != 0) {
        return r9EmitEnvelope(out, cmd, 3, prc, r9ErrnoMessage(prc), {
            {"subcommand", quote(sub)},
            {"offline", boolean(offline)},
            {"hardware_accessed", boolean(hwAccessed)}
        });
    }

    std::vector<std::string> rowItems;
    rowItems.reserve(proposal.size());
    for (std::size_t i = 0; i < proposal.size(); ++i) {
        const DieSenseProposalRow &r = proposal[i];
        rowItems.push_back(object({
            {"point_index", number(static_cast<double>(r.pointIndex))},
            {"ratio", number(static_cast<double>(r.ratio))},
            {"load_current_a", number(r.loadCurrentA)},
            {"target_diesense_mv", number(static_cast<double>(r.targetDieSenseMv))},
            {"proposed_offset_mv", number(static_cast<double>(r.proposedOffsetMv))}
        }));
    }

    const Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(offline)},
        {"hardware_accessed", boolean(hwAccessed)},
        {"llc_level", number(static_cast<double>(llcLevel))},
        {"vrm_ll_mohm", number(vrmLlMohm)},
        {"ac_ll_mohm", number(acLlMohm)},
        {"dc_ll_mohm", number(dcLlMohm)},
        {"selected_row", number(static_cast<double>(row))},
        {"target_diesense_mv", number(static_cast<double>(targetMv))},
        {"rows", array(rowItems)},
        {"formatted_table", quote(core::s05FormatProposedVfTable(proposal))}
    };
    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// Subcommand 7: vf-curve
// ---------------------------------------------------------------------------
int handleVfCurve(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string cmd = args[0];
    const std::string sub = args[1];

    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--per-core", "--include-ring", "--no-ring",
        "--include-atom", "--use-nvl-adc", "--launch-check",
        "--is-amd", "--ec-present", "--is-vzedc"
    };
    const std::vector<std::string> keys = {
        "--capture", "--gen", "--mode", "--bclk-mhz", "--ratios",
        "--core-ids", "--oc-misc-config", "--capid0b",
        "--max-polls", "--poll-delay-us"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }
    if (opts.hasFlag("--include-ring") && opts.hasFlag("--no-ring")) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Conflicting options: --include-ring and --no-ring",
                              {{"subcommand", quote(sub)}});
    }

    S05IntelGen gen = S05IntelGen::AdlRplRkl;
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
    OcmbLimits limits;
    double bclkMhz = 100.0;
    std::uint64_t ocMiscConfig = 0u;
    std::uint64_t capid0BOpt = 0u;
    std::vector<int> sweepRatios;
    std::vector<int> coreIds;

    if (!parseGenOption(opts, S05IntelGen::AdlRplRkl, gen, err) ||
        !parseModeOption(opts, mode, err) ||
        !parseOcmbLimits(opts, limits, err) ||
        !opts.getDouble("--bclk-mhz", bclkMhz, err, 20.0, 700.0, false, 100.0) ||
        !opts.getHex64("--oc-misc-config", ocMiscConfig, err, 0xffffffffu, false, 0u) ||
        !opts.getHex64("--capid0b", capid0BOpt, err, 0xffffffffu, false, 0u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--ratios") &&
        !parseIntList(opts.getString("--ratios"), "--ratios", 1, 120, 64u, sweepRatios, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (opts.hasValue("--core-ids") &&
        !parseIntList(opts.getString("--core-ids"), "--core-ids", 0, 1023, 128u, coreIds, err)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }

    if (opts.hasValue("--capture")) {
        return emitBoardPanelCaptureResult(out, cmd, sub, opts.getString("--capture"),
                                           "s05-vf-curve-sweep", nullptr);
    }

    if (opts.hasFlag("--launch-check")) {
        const bool isAmd = opts.hasFlag("--is-amd");
        OcGateStatus gate;
        gate.ocEnable = true;
        gate.ocOptIn = true;
        gate.ok = true;
        bool hwAccessed = false;

        if (!isAmd && gen == S05IntelGen::NovaLake) {
            R9CliLazyHardware lazyHw(factory);
            R9LiveTransportBundle bundle;
            const int acqRc = lazyHw.acquire(bundle, &err);
            if (acqRc != 0 || !bundle.hasLowLevel()) {
                const int e = (acqRc != 0) ? acqRc : -ENODEV;
                return r9EmitEnvelope(out, cmd, 3, e, err.empty() ? r9ErrnoMessage(e) : err, {
                    {"subcommand", quote(sub)},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            int intelGuardRc = 0;
            if (!requireIntelLiveHostOrEmit(out, cmd, sub, bundle, intelGuardRc)) {
                return intelGuardRc;
            }
            hwAccessed = true;
            std::uint32_t capid0B = static_cast<std::uint32_t>(capid0BOpt);
            if (!opts.hasValue("--capid0b")) {
                const int prc = bundle.lowLevel->pciRead(0u, 0u, 0u, 0xe8u, 4, capid0B);
                if (prc != 0) {
                    return r9EmitEnvelope(out, cmd, 3, prc, r9ErrnoMessage(prc), {
                        {"subcommand", quote(sub)},
                        {"offline", boolean(false)},
                        {"hardware_accessed", boolean(true)}
                    });
                }
            }
            gate = core::s05ReadOcGate(*bundle.lowLevel, capid0B, mode);
        }

        const S05LaunchDecision launch = core::s05EvaluateVfCurveLaunch(
            isAmd, gen, gate, static_cast<std::uint32_t>(ocMiscConfig),
            opts.hasFlag("--ec-present"), opts.hasFlag("--is-vzedc"), mode);
        const int code = (launch.error == 0) ? 0 : 3;
        return r9EmitEnvelope(out, cmd, code, launch.error,
                              launch.error == 0 ? std::string() : launch.dialogMessage, {
            {"subcommand", quote(sub)},
            {"offline", boolean(!hwAccessed)},
            {"hardware_accessed", boolean(hwAccessed)},
            {"gen", quote(genName(gen))},
            {"mode", quote(modeName(mode))},
            {"oc_gate", serializeOcGateStatus(gate)},
            {"launch", serializeLaunchDecision(launch)}
        });
    }

    // Live VF curve sweep actively mutates MSR 0x199/0x620/0x650/0x1AD/0x150 -> requires --apply!
    if (r9RequireApplyFlag(opts, "r9-octvb-vf vf-curve", err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (sweepRatios.empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Live vf-curve sweep requires --ratios (e.g. --ratios 40,45,50)",
                              {{"subcommand", quote(sub)}});
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int e = (acqRc != 0) ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, cmd, 3, e, err.empty() ? r9ErrnoMessage(e) : err, {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }
    int intelGuardRc = 0;
    if (!requireIntelLiveHostOrEmit(out, cmd, sub, bundle, intelGuardRc)) {
        return intelGuardRc;
    }

    VfCurveSweepConfig cfg;
    cfg.gen = gen;
    cfg.perCoreMode = opts.hasFlag("--per-core");
    cfg.includeRing = !opts.hasFlag("--no-ring");
    cfg.includeAtom = opts.hasFlag("--include-atom");
    cfg.useNvlAdc = opts.hasFlag("--use-nvl-adc");
    cfg.bclkMhz = bclkMhz;
    cfg.sweepRatios = sweepRatios;
    cfg.coreIds = coreIds;
    cfg.mode = mode;
    cfg.limits = limits;

    const VfCurveSweepResult res = core::s05RunVfCurveSweep(*bundle.lowLevel, cfg, nullptr);
    const Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(res.error == 0)},
        {"gen", quote(genName(gen))},
        {"mode", quote(modeName(mode))},
        {"per_core", boolean(cfg.perCoreMode)},
        {"turbo_limits_restored", boolean(res.turboLimitsRestored)},
        {"nvl_turbo_get_calls_in_finish", number(static_cast<double>(res.nvlTurboGetCallsInFinish))},
        {"nvl_turbo_set_calls_in_finish", number(static_cast<double>(res.nvlTurboSetCallsInFinish))},
        {"csv_filename", quote(res.csvFilename)},
        {"csv_content", quote(res.csvContent)},
        {"formatted_text", quote(res.formattedText)},
        {"big_samples", serializeVfCurveSamples(res.bigSamples)},
        {"ring_samples", serializeVfCurveSamples(res.ringSamples)},
        {"atom_samples", serializeVfCurveSamples(res.atomSamples)},
        {"per_core_samples", serializeVfCurveSamples(res.perCoreSamples)}
    };
    if (res.error != 0) {
        return r9EmitEnvelope(out, cmd, 3, res.error, r9ErrnoMessage(res.error), data);
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// Subcommand 8: vf-trace
// ---------------------------------------------------------------------------
int handleVfTrace(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    const std::string cmd = args[0];
    const std::string sub = args[1];

    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--not-ready"};
    const std::vector<std::string> keys = {
        "--capture", "--gen", "--mode", "--cpu", "--bclk-mhz", "--samples"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    S05IntelGen gen = S05IntelGen::AdlRplRkl;
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
    std::uint64_t cpu = 0u;
    double bclkMhz = 100.0;
    std::uint64_t sampleCount = 1u;

    if (!parseGenOption(opts, S05IntelGen::AdlRplRkl, gen, err) ||
        !parseModeOption(opts, mode, err) ||
        !opts.getUInt64("--cpu", cpu, err, 65535u, false, 0u) ||
        !opts.getDouble("--bclk-mhz", bclkMhz, err, 20.0, 700.0, false, 100.0) ||
        !opts.getUInt64("--samples", sampleCount, err, 64u, false, 1u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (sampleCount == 0u) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "--samples must be at least 1",
                              {{"subcommand", quote(sub)}});
    }

    if (opts.hasValue("--capture")) {
        return emitBoardPanelCaptureResult(out, cmd, sub, opts.getString("--capture"),
                                           "s05-vf-trace-poll", nullptr);
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int e = (acqRc != 0) ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, cmd, 3, e, err.empty() ? r9ErrnoMessage(e) : err, {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }
    int intelGuardRc = 0;
    if (!requireIntelLiveHostOrEmit(out, cmd, sub, bundle, intelGuardRc)) {
        return intelGuardRc;
    }

    S05VfTraceSession session(gen, static_cast<unsigned>(cpu), bclkMhz, mode);
    const bool ready = !opts.hasFlag("--not-ready");
    session.setCanStart(ready);

    std::vector<VfCurveSample> samples;
    samples.reserve(static_cast<std::size_t>(sampleCount));
    int stepRc = 0;
    for (std::uint64_t i = 0u; i < sampleCount; ++i) {
        VfCurveSample s;
        stepRc = session.step(*bundle.lowLevel, s);
        if (stepRc != 0) break;
        samples.push_back(s);
    }
    session.shutdown();

    const Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"gen", quote(genName(gen))},
        {"mode", quote(modeName(mode))},
        {"cpu", number(static_cast<double>(cpu))},
        {"bclk_mhz", number(bclkMhz)},
        {"ready", boolean(ready)},
        {"samples", serializeVfCurveSamples(samples)}
    };
    if (stepRc != 0) {
        return r9EmitEnvelope(out, cmd, 3, stepRc,
                              stepRc == -EAGAIN ? std::string("Trace session not ready") : r9ErrnoMessage(stepRc),
                              data);
    }
    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// Subcommand 9: oc-gate
// ---------------------------------------------------------------------------
int handleOcGate(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory) {
    const std::string cmd = args[0];
    const std::string sub = args[1];

    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--core-non-empty", "--ring-non-empty",
        "--ec-present", "--is-vzedc", "--is-amd", "--legacy-build",
        "--read-octvb-support", "--read-bclk", "--read-acdc-ll"
    };
    const std::vector<std::string> keys = {
        "--capture", "--gen", "--mode", "--capid0b", "--oc-misc-config",
        "--mmio-base", "--max-polls", "--poll-delay-us"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote(sub)}});
    }

    S05IntelGen gen = S05IntelGen::NovaLake;
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
    OcmbLimits limits;
    std::uint64_t capid0BOpt = 0u;
    std::uint64_t ocMiscConfig = 0u;
    std::uint64_t mmioBase = 0u;

    if (!parseGenOption(opts, S05IntelGen::NovaLake, gen, err) ||
        !parseModeOption(opts, mode, err) ||
        !parseOcmbLimits(opts, limits, err) ||
        !opts.getHex64("--capid0b", capid0BOpt, err, 0xffffffffu, false, 0u) ||
        !opts.getHex64("--oc-misc-config", ocMiscConfig, err, 0xffffffffu, false, 0u) ||
        !opts.getHex64("--mmio-base", mmioBase, err, ~static_cast<std::uint64_t>(0), false, 0u)) {
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, err, {{"subcommand", quote(sub)}});
    }

    const bool coreNonEmpty = !opts.hasFlag("--ring-non-empty") || opts.hasFlag("--core-non-empty");
    const bool ringNonEmpty = opts.hasFlag("--ring-non-empty");
    const bool ecPresent = opts.hasFlag("--ec-present");
    const bool isVzedc = opts.hasFlag("--is-vzedc");
    const bool isAmd = opts.hasFlag("--is-amd");
    const bool isR8Build = !opts.hasFlag("--legacy-build");

    if (opts.hasValue("--capture")) {
        const std::string capturePath = opts.getString("--capture");
        std::string jsonText;
        const int readRc = r9ReadCaptureFileText(capturePath, jsonText, err);
        if (readRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, readRc, err, {
                {"subcommand", quote(sub)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }

        try {
            using core::capture_json::Json;
            const Json root = core::capture_json::Parser(jsonText, core::BoardPanelCaptureMaxBytes).parse();
            if (root.kind == Json::Object && root.has("schema") && root.has("board") &&
                root.has("action") && root.has("inputs")) {
                return emitBoardPanelCaptureResult(out, cmd, sub, capturePath, "s05-", nullptr);
            }
            if (root.kind != Json::Object) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Expected JSON object for oc-gate capture", {
                    {"subcommand", quote(sub)},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }

            std::uint64_t capidVal = capid0BOpt;
            OfflineOcGateBus memBus;
            if (root.has("capid0b") && !parseJsonU64(root.at("capid0b"), capidVal)) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid capid0b in oc-gate capture", {
                    {"subcommand", quote(sub)},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            if (root.has("msr_194") && !parseJsonU64(root.at("msr_194"), memBus.msr194)) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid msr_194 in oc-gate capture", {
                    {"subcommand", quote(sub)},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            if (root.has("msr_195") && !parseJsonU64(root.at("msr_195"), memBus.msr195)) {
                return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid msr_195 in oc-gate capture", {
                    {"subcommand", quote(sub)},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            bool octvbSupported = true;
            if (root.has("octvb_supported")) {
                const Json &s = root.at("octvb_supported");
                if (s.kind != Json::Boolean) {
                    return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid octvb_supported boolean", {
                        {"subcommand", quote(sub)},
                        {"offline", boolean(true)},
                        {"hardware_accessed", boolean(false)}
                    });
                }
                octvbSupported = (s.text == "true");
            }
            if (root.has("oc_misc_config")) {
                if (!parseJsonU64(root.at("oc_misc_config"), ocMiscConfig)) {
                    return r9EmitEnvelope(out, cmd, 3, -EINVAL, "Invalid oc_misc_config", {
                        {"subcommand", quote(sub)},
                        {"offline", boolean(true)},
                        {"hardware_accessed", boolean(false)}
                    });
                }
            }

            const std::uint32_t cap32 = static_cast<std::uint32_t>(capidVal & 0xffffffffu);
            const OcGateStatus gate = core::s05ReadOcGate(memBus, cap32, mode);
            const S05LaunchDecision octvbLaunch = core::s05EvaluateOctvbLaunch(gen, octvbSupported, isR8Build);
            const S05LaunchDecision vfLaunch = core::s05EvaluateVfPointsLaunch(
                gen, gate, coreNonEmpty, ringNonEmpty, static_cast<std::uint32_t>(ocMiscConfig),
                ecPresent, isVzedc, isR8Build, mode);
            const S05LaunchDecision curveLaunch = core::s05EvaluateVfCurveLaunch(
                isAmd, gen, gate, static_cast<std::uint32_t>(ocMiscConfig), ecPresent, isVzedc, mode);
            const S05ScrollBarAudit scrollAudit = core::s05AuditOctvbScrollSafety(mode);

            const Fields data = {
                {"subcommand", quote(sub)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"gen", quote(genName(gen))},
                {"gen_auto_detected", boolean(false)},
                {"platform", quote("offline")},
                {"mode", quote(modeName(mode))},
                {"capid0b", quote(r9HexString(cap32, 4u))},
                {"capid0b_valid", boolean(gate.capid0bValid)},
                {"oc_lock", boolean(gate.ocLock)},
                {"oc_enable", boolean(gate.ocEnable)},
                {"oc_enable_source", quote(gate.ocEnableSource)},
                {"oc_bins", number(static_cast<double>(gate.ocBins))},
                {"ocmb_caps", quote(r9HexString(gate.ocmbCapsRaw, 4u))},
                {"oc_optin", boolean(gate.ocOptIn)},
                {"ok", boolean(gate.ok)},
                {"warning_text", quote(gate.warningText)},
                {"octvb_launch", serializeLaunchDecision(octvbLaunch)},
                {"vf_points_launch", serializeLaunchDecision(vfLaunch)},
                {"vf_curve_launch", serializeLaunchDecision(curveLaunch)},
                {"scroll_audit", object({
                    {"uses_safe_scroll_area", boolean(scrollAudit.usesSafeScrollArea)},
                    {"scroll_bar_is_null_in_elf", boolean(scrollAudit.scrollBarIsNullInElf)},
                    {"mutates_child_geometry_in_paint", boolean(scrollAudit.mutatesChildGeometryInPaint)}
                })}
            };
            return r9EmitEnvelope(out, cmd, 0, 0, "", data);
        } catch (const std::invalid_argument &ex) {
            return r9EmitEnvelope(out, cmd, 3, -EINVAL, ex.what(), {
                {"subcommand", quote(sub)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int e = (acqRc != 0) ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, cmd, 3, e, err.empty() ? r9ErrnoMessage(e) : err, {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)}
        });
    }
    int intelGuardRc = 0;
    if (!requireIntelLiveHostOrEmit(out, cmd, sub, bundle, intelGuardRc)) {
        return intelGuardRc;
    }

    R8LowLevelBus &bus = *bundle.lowLevel;
    core::S05HostInfo host;
    (void)core::s05DetectIntelHost(bus, host);
    bool genAutoDetected = false;
    if (!opts.hasValue("--gen") && host.detected) {
        gen = host.detectedGen;
        genAutoDetected = true;
    }

    const bool hasExplicitCapid = opts.hasValue("--capid0b");
    std::uint32_t capid0B = static_cast<std::uint32_t>(capid0BOpt);
    int pciErr = 0;
    const OcGateStatus gate = core::s05ReadOcGateAuto(
        bus, hasExplicitCapid, capid0B, mode, limits, &capid0B, &pciErr);
    if (pciErr != 0) {
        return r9EmitEnvelope(out, cmd, 3, pciErr, r9ErrnoMessage(pciErr), {
            {"subcommand", quote(sub)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)}
        });
    }

    bool octvbSupported = true;
    if (opts.hasFlag("--read-octvb-support")) {
        const int supRc = core::s05ReadOctvbSupport(bus, octvbSupported, limits);
        if (supRc != 0) {
            return r9EmitEnvelope(out, cmd, 3, supRc, r9ErrnoMessage(supRc), {
                {"subcommand", quote(sub)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
    }

    const S05LaunchDecision octvbLaunch = core::s05EvaluateOctvbLaunch(gen, octvbSupported, isR8Build);
    const S05LaunchDecision vfLaunch = core::s05EvaluateVfPointsLaunch(
        gen, gate, coreNonEmpty, ringNonEmpty, static_cast<std::uint32_t>(ocMiscConfig),
        ecPresent, isVzedc, isR8Build, mode);
    const S05LaunchDecision curveLaunch = core::s05EvaluateVfCurveLaunch(
        isAmd, gen, gate, static_cast<std::uint32_t>(ocMiscConfig), ecPresent, isVzedc, mode);
    const S05ScrollBarAudit scrollAudit = core::s05AuditOctvbScrollSafety(mode);

    Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"gen", quote(genName(gen))},
        {"gen_auto_detected", boolean(genAutoDetected)},
        {"platform", quote(host.platformTag)},
        {"mode", quote(modeName(mode))},
        {"capid0b", quote(r9HexString(capid0B, 4u))},
        {"capid0b_valid", boolean(gate.capid0bValid)},
        {"oc_lock", boolean(gate.ocLock)},
        {"oc_enable", boolean(gate.ocEnable)},
        {"oc_enable_source", quote(gate.ocEnableSource)},
        {"oc_bins", number(static_cast<double>(gate.ocBins))},
        {"ocmb_caps", quote(r9HexString(gate.ocmbCapsRaw, 4u))},
        {"oc_optin", boolean(gate.ocOptIn)},
        {"ok", boolean(gate.ok)},
        {"warning_text", quote(gate.warningText)},
        {"octvb_launch", serializeLaunchDecision(octvbLaunch)},
        {"vf_points_launch", serializeLaunchDecision(vfLaunch)},
        {"vf_curve_launch", serializeLaunchDecision(curveLaunch)},
        {"scroll_audit", object({
            {"uses_safe_scroll_area", boolean(scrollAudit.usesSafeScrollArea)},
            {"scroll_bar_is_null_in_elf", boolean(scrollAudit.scrollBarIsNullInElf)},
            {"mutates_child_geometry_in_paint", boolean(scrollAudit.mutatesChildGeometryInPaint)}
        })}
    };

    if (opts.hasFlag("--read-octvb-support")) {
        data.push_back(std::make_pair(std::string("octvb_supported"), boolean(octvbSupported)));
    }
    if (opts.hasFlag("--read-bclk")) {
        double ocmbBclk = 0.0;
        const int brc = core::s05ReadIntelBclkOcmb(bus, ocmbBclk, mode, limits);
        if (brc != 0) {
            return r9EmitEnvelope(out, cmd, 3, brc, r9ErrnoMessage(brc), data);
        }
        data.push_back(std::make_pair(std::string("bclk_ocmb_mhz"), number(ocmbBclk)));
        if (opts.hasValue("--mmio-base")) {
            double socBclk = 100.0;
            const int src = core::s05ReadIntelSocBclk(bus, mmioBase, socBclk);
            if (src != 0) {
                return r9EmitEnvelope(out, cmd, 3, src, r9ErrnoMessage(src), data);
            }
            data.push_back(std::make_pair(std::string("bclk_soc_mhz"), number(socBclk)));
        }
    }
    if (opts.hasFlag("--read-acdc-ll")) {
        double acMohm = 0.0;
        double dcMohm = 0.0;
        const int lrc = core::s05ReadAcDcLoadlineMohm(bus, acMohm, dcMohm);
        if (lrc != 0) {
            return r9EmitEnvelope(out, cmd, 3, lrc, r9ErrnoMessage(lrc), data);
        }
        data.push_back(std::make_pair(std::string("ac_ll_mohm"), number(acMohm)));
        data.push_back(std::make_pair(std::string("dc_ll_mohm"), number(dcMohm)));
    }

    return r9EmitEnvelope(out, cmd, 0, 0, "", data);
}

} // namespace

bool isR9D09Command(const std::string &name) {
    return name == "r9-octvb-vf";
}

int runR9D09Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    if (args.empty() || !isR9D09Command(args[0])) {
        const std::string cmd = args.empty() ? std::string() : args[0];
        return r9EmitEnvelope(out, cmd, 2, -EINVAL, "Unknown R9 D09 command", {});
    }
    if (args.size() < 2u) {
        return r9EmitEnvelope(
            out, args[0], 2, -EINVAL,
            "Missing subcommand for r9-octvb-vf (expected one of: octvb-read, octvb-write, octvb-boost, vf-read, vf-write, diesense-propose, vf-curve, vf-trace, oc-gate)",
            {});
    }

    const std::string &sub = args[1];
    if (sub == "octvb-read") return handleOctvbRead(args, out, factory);
    if (sub == "octvb-write") return handleOctvbWrite(args, out, factory);
    if (sub == "octvb-boost") return handleOctvbBoost(args, out, factory);
    if (sub == "vf-read") return handleVfRead(args, out, factory);
    if (sub == "vf-write") return handleVfWrite(args, out, factory);
    if (sub == "diesense-propose") return handleDieSensePropose(args, out, factory);
    if (sub == "vf-curve") return handleVfCurve(args, out, factory);
    if (sub == "vf-trace") return handleVfTrace(args, out, factory);
    if (sub == "oc-gate") return handleOcGate(args, out, factory);

    return r9EmitEnvelope(out, args[0], 2, -EINVAL,
                          "Unknown r9-octvb-vf subcommand: " + sub, {});
}

const char *r9D09HelpAppendix() {
    return "\nR9 D09 Intel OCTVB, V/F Points, DieSense & VF Curve commands:\n"
           "  r9-octvb-vf octvb-read [--gen cml|adl|arl|nvl|spr] [--selector N] [--cu 0|1] [--nvl-core-ids ID,...] [--check-support] [--read-bclk] [--capture FILE] [--json]\n"
           "  r9-octvb-vf octvb-write --apply [--gen ...] --rows TA:BA:TB[:BB][;...] | --arl-global2 ... [--tvb-clip-enable|--tvb-clip-disable] [--capture FILE] [--json]\n"
           "  r9-octvb-vf octvb-boost --apply [--gen adl|arl|nvl] [--kind plus1|plus2|until_mhz] [--target-mhz M] [--bclk-mhz M] [--cu 0|1] [--is-rpl] [--capture FILE] [--json]\n"
           "  r9-octvb-vf vf-read [--gen cml|adl|arl|nvl|spr] [--domain D] [--core-or-tile N] [--per-core] [--nvl-core-ids ID,...] [--read-telemetry] [--capture FILE] [--json]\n"
           "  r9-octvb-vf vf-write --apply [--gen ...] [--domain D] [--core-or-tile N] [--per-core] [--legacy-ring-writer] --row R --offset-mv MV [--capture FILE] [--json]\n"
           "  r9-octvb-vf diesense-propose --llc-level 1..8 --row R --target-mv MV [--vf-points R:OFF;... --ac-ll-mohm A --dc-ll-mohm D] [--capture FILE] [--json]\n"
           "  r9-octvb-vf vf-curve --apply [--gen ...] --ratios R,... [--per-core --core-ids C,...] [--no-ring] [--include-atom] | --launch-check | --capture FILE [--json]\n"
           "  r9-octvb-vf vf-trace [--gen cml|adl|arl|nvl|spr] [--cpu N] [--bclk-mhz M] [--samples N] [--not-ready] [--capture FILE] [--json]\n"
           "  r9-octvb-vf oc-gate [--gen ...] [--capid0b HEX] [--read-octvb-support] [--read-bclk] [--read-acdc-ll] [--capture FILE] [--json]\n";
}

} } // namespace octool::cli
