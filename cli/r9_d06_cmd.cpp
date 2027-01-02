// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d06_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/amd_pm.h"
#include "core/board_panel.h"
#include "core/bounded_json.h"
#include "core/r84_s03_amd_oc.h"
#include "core/r8_amd_gaps.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#ifdef __linux__
#include <dirent.h>
#endif
#include <fstream>
#include <map>
#include <ostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace cli {

namespace {

constexpr const char *kCmdName = "r9-amd-oc";

std::string trimAscii(const std::string &s) {
    std::size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b])) != 0) ++b;
    std::size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1u])) != 0) --e;
    return s.substr(b, e - b);
}

std::string toLowerAscii(const std::string &s) {
    std::string out = s;
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

std::vector<std::string> splitChar(const std::string &text, char sep) {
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

bool parseS03Mode(const R9CliOptions &opts, core::R84S03Mode &out, std::string &errOut) {
    out = core::R84S03Mode::SafeHardwareWrite;
    if (!opts.hasValue("--mode")) return true;
    const std::string m = toLowerAscii(trimAscii(opts.getString("--mode")));
    if (m == "safe") {
        out = core::R84S03Mode::SafeHardwareWrite;
        return true;
    }
    if (m == "replay") {
        out = core::R84S03Mode::FaithfulElfReplay;
        return true;
    }
    errOut = "Invalid --mode (expected 'safe' or 'replay'): " + opts.getString("--mode");
    return false;
}

bool parseAmdExecMode(const R9CliOptions &opts, core::R8AmdExecMode &out, std::string &errOut) {
    out = core::R8AmdExecMode::SafeHardwareWrite;
    if (!opts.hasValue("--mode")) return true;
    const std::string m = toLowerAscii(trimAscii(opts.getString("--mode")));
    if (m == "safe") {
        out = core::R8AmdExecMode::SafeHardwareWrite;
        return true;
    }
    if (m == "replay") {
        out = core::R8AmdExecMode::FaithfulElfReplay;
        return true;
    }
    errOut = "Invalid --mode (expected 'safe' or 'replay'): " + opts.getString("--mode");
    return false;
}

const char *s03ModeName(core::R84S03Mode mode) {
    return (mode == core::R84S03Mode::SafeHardwareWrite) ? "safe" : "replay";
}

const char *amdExecModeName(core::R8AmdExecMode mode) {
    return (mode == core::R8AmdExecMode::SafeHardwareWrite) ? "safe" : "replay";
}

bool parseDoubleCsv(const std::string &text, std::vector<double> &out, std::string &errOut) {
    out.clear();
    const std::string t = trimAscii(text);
    if (t.empty()) return true;
    const std::vector<std::string> parts = splitChar(t, ',');
    out.reserve(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        double v = 0.0;
        if (!R9CliOptions::parseDouble(parts[i], v)) {
            errOut = "Invalid floating-point item in list: " + parts[i];
            out.clear();
            return false;
        }
        out.push_back(v);
    }
    return true;
}

bool parseFloatCsv(const std::string &text, std::vector<float> &out, std::string &errOut) {
    std::vector<double> tmp;
    if (!parseDoubleCsv(text, tmp, errOut)) return false;
    out.clear();
    out.reserve(tmp.size());
    for (std::size_t i = 0; i < tmp.size(); ++i) {
        out.push_back(static_cast<float>(tmp[i]));
    }
    return true;
}

bool parseIntCsv(const std::string &text, std::vector<int> &out,
                 std::int64_t minVal, std::int64_t maxVal, std::string &errOut) {
    out.clear();
    const std::string t = trimAscii(text);
    if (t.empty()) return true;
    const std::vector<std::string> parts = splitChar(t, ',');
    out.reserve(parts.size());
    for (std::size_t i = 0; i < parts.size(); ++i) {
        std::int64_t v = 0;
        if (!R9CliOptions::parseInt64(parts[i], v, minVal, maxVal)) {
            errOut = "Invalid integer item in list: " + parts[i];
            out.clear();
            return false;
        }
        out.push_back(static_cast<int>(v));
    }
    return true;
}

bool parseKeyValueEdits(const std::string &text,
                        std::map<std::string, std::string> &out,
                        std::string &errOut) {
    out.clear();
    const std::string t = trimAscii(text);
    if (t.empty()) return true;
    const std::vector<std::string> parts = splitChar(t, ',');
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string item = trimAscii(parts[i]);
        const std::size_t eq = item.find('=');
        if (eq == std::string::npos || eq == 0u) {
            errOut = "Expected key=value in --edits: " + item;
            out.clear();
            return false;
        }
        const std::string key = trimAscii(item.substr(0, eq));
        const std::string val = trimAscii(item.substr(eq + 1u));
        if (key.empty()) {
            errOut = "Empty key in --edits";
            out.clear();
            return false;
        }
        out[key] = val;
    }
    return true;
}

bool decodeHexString(const std::string &hexRaw,
                     std::vector<std::uint8_t> &out,
                     std::string &errOut) {
    out.clear();
    std::string hex;
    hex.reserve(hexRaw.size());
    for (std::size_t i = 0; i < hexRaw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(hexRaw[i]);
        if (std::isspace(c) != 0) continue;
        hex.push_back(static_cast<char>(c));
    }
    if (hex.size() >= 2u && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) {
        hex.erase(0, 2u);
    }
    if (hex.empty() || (hex.size() & 1u) != 0u) {
        errOut = "Hex payload must be non-empty with even number of hex digits";
        return false;
    }
    out.reserve(hex.size() / 2u);
    for (std::size_t i = 0; i < hex.size(); i += 2u) {
        const unsigned hi = core::capture_json::hexDigit(hex[i]);
        const unsigned lo = core::capture_json::hexDigit(hex[i + 1u]);
        if (hi >= 16u || lo >= 16u) {
            errOut = "Invalid hex digit in payload";
            out.clear();
            return false;
        }
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return true;
}

bool parsePerfBiasPresetName(const std::string &raw, core::PerfBiasPreset &out) {
    const std::string key = toLowerAscii(trimAscii(raw));
    if (key == "defaults" || key == "default") { out = core::PerfBiasPreset::Defaults; return true; }
    if (key == "aida") { out = core::PerfBiasPreset::Aida; return true; }
    if (key == "cinebench gentle" || key == "cinebench-gentle") { out = core::PerfBiasPreset::CinebenchGentle; return true; }
    if (key == "cinebench aggressive" || key == "cinebench-aggressive") { out = core::PerfBiasPreset::CinebenchAggressive; return true; }
    if (key == "geekbench3" || key == "geekbench-3") { out = core::PerfBiasPreset::GeekBench3; return true; }
    if (key == "final fantasy 14" || key == "final-fantasy-14" || key == "ff14") { out = core::PerfBiasPreset::FinalFantasy14; return true; }
    if (key == "wukong") { out = core::PerfBiasPreset::Wukong; return true; }
    if (key == "cyberpunk") { out = core::PerfBiasPreset::Cyberpunk; return true; }
    if (key == "gpu pi" || key == "gpupi" || key == "gpu-pi") { out = core::PerfBiasPreset::GpuPi; return true; }
    if (key == "y cruncher 2.5b 4-dimm" || key == "ycruncher-25b-4dimm") { out = core::PerfBiasPreset::YCruncher25B4Dimm; return true; }
    if (key == "y cruncher 2.5b 8-dimm" || key == "ycruncher-25b-8dimm") { out = core::PerfBiasPreset::YCruncher25B8Dimm; return true; }
    if (key == "7 zip 4-dimm" || key == "7zip-4dimm") { out = core::PerfBiasPreset::SevenZip4Dimm; return true; }
    if (key == "7 zip 8-dimm" || key == "7zip-8dimm") { out = core::PerfBiasPreset::SevenZip8Dimm; return true; }
    if (key == "3dmark cpu" || key == "3dmark-cpu") { out = core::PerfBiasPreset::ThreeDMarkCpu; return true; }
    if (key == "y cruncher 1b 8-dimm" || key == "ycruncher-1b-8dimm") { out = core::PerfBiasPreset::YCruncher1B8Dimm; return true; }
    if (key == "y cruncher 1b 4-dimm" || key == "ycruncher-1b-4dimm") { out = core::PerfBiasPreset::YCruncher1B4Dimm; return true; }
    return false;
}

bool parseAmdVfButtonName(const std::string &raw, core::AmdVfButton &out) {
    const std::string key = toLowerAscii(trimAscii(raw));
    if (key == "1" || key == "get-max-freq") { out = core::AmdVfButton::GetMaxFreq; return true; }
    if (key == "2" || key == "get-volt") { out = core::AmdVfButton::GetVolt; return true; }
    if (key == "3" || key == "get-scaling") { out = core::AmdVfButton::GetScaling; return true; }
    if (key == "4" || key == "get-sp") { out = core::AmdVfButton::GetSp; return true; }
    if (key == "5" || key == "get-boost-curve") { out = core::AmdVfButton::GetBoostCurve; return true; }
    if (key == "6" || key == "loop-boost-curve") { out = core::AmdVfButton::LoopBoostCurve; return true; }
    if (key == "7" || key == "get-all-round-perf") { out = core::AmdVfButton::GetAllRoundPerf; return true; }
    if (key == "8" || key == "get-vf-before-stretch") { out = core::AmdVfButton::GetVfBeforeStretch; return true; }
    if (key == "9" || key == "get-vf") { out = core::AmdVfButton::GetVf; return true; }
    if (key == "10" || key == "get-both") { out = core::AmdVfButton::GetBoth; return true; }
    if (key == "11" || key == "save-csv") { out = core::AmdVfButton::SaveCsv; return true; }
    if (key == "12" || key == "loop-focus-cores") { out = core::AmdVfButton::LoopFocusCores; return true; }
    if (key == "13" || key == "trace-vf") { out = core::AmdVfButton::TraceVf; return true; }
    return false;
}

bool parseAmdVfWorkerKindName(const std::string &raw, core::AmdVfWorkerKind &out) {
    const std::string key = toLowerAscii(trimAscii(raw));
    if (key == "group") { out = core::AmdVfWorkerKind::GroupThread; return true; }
    if (key == "working") { out = core::AmdVfWorkerKind::WorkingThread; return true; }
    if (key == "working2") { out = core::AmdVfWorkerKind::WorkingThread2; return true; }
    if (key == "percore-reading") { out = core::AmdVfWorkerKind::PercoreReadingThread; return true; }
    if (key == "percore-reading2") { out = core::AmdVfWorkerKind::PercoreReadingThread2; return true; }
    if (key == "reader") { out = core::AmdVfWorkerKind::ReaderThread; return true; }
    if (key == "reader-aff") { out = core::AmdVfWorkerKind::ReaderThreadAff; return true; }
    if (key == "trace") { out = core::AmdVfWorkerKind::TraceThread; return true; }
    if (key == "working-base") { out = core::AmdVfWorkerKind::WorkingThreadBase; return true; }
    if (key == "working-aff") { out = core::AmdVfWorkerKind::WorkingThreadAff; return true; }
    return false;
}

std::string stringVectorJson(const std::vector<std::string> &v) {
    std::vector<std::string> items;
    items.reserve(v.size());
    for (std::size_t i = 0; i < v.size(); ++i) items.push_back(quote(v[i]));
    return array(items);
}

std::string floatVectorJson(const std::vector<float> &v) {
    std::vector<std::string> items;
    items.reserve(v.size());
    for (std::size_t i = 0; i < v.size(); ++i) items.push_back(number(static_cast<double>(v[i])));
    return array(items);
}

std::string uintVectorJson(const std::vector<unsigned> &v) {
    std::vector<std::string> items;
    items.reserve(v.size());
    for (std::size_t i = 0; i < v.size(); ++i) items.push_back(number(static_cast<double>(v[i])));
    return array(items);
}

std::string intArray16Json(const std::array<int, 16> &a) {
    std::vector<std::string> items;
    items.reserve(16u);
    for (std::size_t i = 0; i < 16u; ++i) items.push_back(number(static_cast<double>(a[i])));
    return array(items);
}

std::string boardPanelFieldsJson(const std::vector<core::BoardPanelField> &fields) {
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

std::string tr5FieldEventsJson(const std::vector<core::R8Tr5FieldEvent> &events) {
    std::vector<std::string> items;
    items.reserve(events.size());
    for (std::size_t i = 0; i < events.size(); ++i) {
        items.push_back(object({
            {"control", quote(events[i].control)},
            {"label", quote(events[i].label)},
            {"target", quote(events[i].target)},
            {"blocked", boolean(events[i].blocked)},
            {"blocker", quote(events[i].blocker)},
            {"encoded_value", number(static_cast<double>(events[i].encodedValue))},
            {"encoded_hex", quote(r9HexString(events[i].encodedValue))},
            {"error", number(static_cast<double>(events[i].error))}
        }));
    }
    return array(items);
}

std::string graniteBoundariesJson(const std::vector<core::GraniteOpenBoundaryRecord> &recs) {
    std::vector<std::string> items;
    items.reserve(recs.size());
    for (std::size_t i = 0; i < recs.size(); ++i) {
        items.push_back(object({
            {"gap_id", quote(recs[i].gapId)},
            {"title", quote(recs[i].title)},
            {"static_evidence", quote(recs[i].staticEvidence)},
            {"open_boundary_reason", quote(recs[i].openBoundaryReason)},
            {"resolved", boolean(false)},
            {"same_boot_verified", boolean(false)},
            {"mp5_commit_verified", boolean(false)},
            {"physical_core_binding_verified", boolean(false)},
            {"physical_unit_verified", boolean(false)},
            {"upstream_producer_verified", boolean(false)},
            {"runtime_write_enabled", boolean(false)}
        }));
    }
    return array(items);
}

std::string mbecBoundariesJson(const std::vector<core::R8Mbec1405BoundaryRecord> &recs) {
    std::vector<std::string> items;
    items.reserve(recs.size());
    for (std::size_t i = 0; i < recs.size(); ++i) {
        items.push_back(object({
            {"gap_id", quote(recs[i].gapId)},
            {"title", quote(recs[i].title)},
            {"verified_static_evidence", quote(recs[i].verifiedStaticEvidence)},
            {"open_boundary_reason", quote(recs[i].openBoundaryReason)},
            {"resolved", boolean(false)},
            {"new_elf_evidence_added", boolean(false)},
            {"external_capsule_present", boolean(false)},
            {"physical_pin_and_unit_verified", boolean(false)},
            {"timer_clock_hz_verified", boolean(false)},
            {"normal_callers_verified", boolean(false)},
            {"selector_9d79_caller_verified", boolean(false)}
        }));
    }
    return array(items);
}

// ---------------------------------------------------------------------------
// Offline In-Memory Bus (Zero Hardware Access) for Offline Capture Decoding
// ---------------------------------------------------------------------------
class OfflineClock final : public core::R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override { now_ += us; return 0; }
private:
    std::uint64_t now_ = 0;
};

class OfflineLowLevelBus final : public core::R8LowLevelBus {
public:
    std::map<std::uint64_t, std::uint32_t> mmio32;
    std::map<std::uint32_t, std::uint32_t> pci32;
    std::map<std::uint32_t, core::CpuIdReply> cpuidLeaves;

    static std::uint32_t pciKey(unsigned b, unsigned d, unsigned f, std::uint16_t off) {
        return (b << 24) | (d << 19) | (f << 16) | off;
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return 0; }
    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        const auto it = mmio32.find(phys);
        out = (it != mmio32.end()) ? it->second : 0u;
        return 0;
    }
    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        mmio32[phys] = static_cast<std::uint32_t>(value & UINT64_C(0xffffffff));
        return 0;
    }
    int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
        const auto it = pci32.find(pciKey(b, d, f, off));
        out = (it != pci32.end()) ? it->second : 0u;
        return 0;
    }
    int pciWrite(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t val) override {
        pci32[pciKey(b, d, f, off)] = val;
        return 0;
    }
    int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { out = 0; return 0; }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { return 0; }
    core::CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        const auto it = cpuidLeaves.find(leaf);
        return (it != cpuidLeaves.end()) ? it->second : core::CpuIdReply();
    }
    core::R8Clock &clock() override { return clk_; }

private:
    OfflineClock clk_;
};

#ifdef __linux__
bool parseLinuxCpuList(const std::string &text, std::set<unsigned> &cpusOut) {
    cpusOut.clear();
    const std::string t = trimAscii(text);
    if (t.empty()) return false;
    const std::vector<std::string> parts = splitChar(t, ',');
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string tok = trimAscii(parts[i]);
        if (tok.empty()) return false;
        const std::size_t dash = tok.find('-');
        if (dash == std::string::npos) {
            std::uint64_t id = 0;
            if (!R9CliOptions::parseUInt64(tok, id, 4095u)) return false;
            cpusOut.insert(static_cast<unsigned>(id));
        } else {
            const std::string loStr = trimAscii(tok.substr(0u, dash));
            const std::string hiStr = trimAscii(tok.substr(dash + 1u));
            std::uint64_t lo = 0, hi = 0;
            if (!R9CliOptions::parseUInt64(loStr, lo, 4095u) ||
                !R9CliOptions::parseUInt64(hiStr, hi, 4095u) ||
                lo > hi) {
                return false;
            }
            for (std::uint64_t id = lo; id <= hi; ++id) {
                cpusOut.insert(static_cast<unsigned>(id));
            }
        }
    }
    return !cpusOut.empty();
}

bool readLinuxIntFile(const std::string &path, int &valOut) {
    valOut = 0;
    std::ifstream ifs(path.c_str());
    if (!ifs) return false;
    std::string line;
    if (!std::getline(ifs, line)) return false;
    std::int64_t parsed = 0;
    if (!R9CliOptions::parseInt64(line, parsed, -1000000, 1000000)) return false;
    valOut = static_cast<int>(parsed);
    return true;
}

bool readLinuxCpuTopology(const std::string &sysCpuRoot,
                          unsigned &logicalCpusOut,
                          unsigned &physicalCoresOut) {
    logicalCpusOut = 0u;
    physicalCoresOut = 0u;
    std::ifstream onlineIfs((sysCpuRoot + "/online").c_str());
    if (!onlineIfs) return false;
    std::string onlineLine;
    if (!std::getline(onlineIfs, onlineLine)) return false;

    std::set<unsigned> onlineCpus;
    if (!parseLinuxCpuList(onlineLine, onlineCpus)) return false;
    logicalCpusOut = static_cast<unsigned>(onlineCpus.size());

    std::set<std::pair<int, std::pair<int, int> > > uniqueCores;
    for (std::set<unsigned>::const_iterator it = onlineCpus.begin();
         it != onlineCpus.end(); ++it) {
        const std::string topoBase =
            sysCpuRoot + "/cpu" + std::to_string(*it) + "/topology/";
        int pkgId = 0;
        int coreId = 0;
        if (readLinuxIntFile(topoBase + "physical_package_id", pkgId) &&
            readLinuxIntFile(topoBase + "core_id", coreId)) {
            int dieId = 0;
            (void)readLinuxIntFile(topoBase + "die_id", dieId);
            uniqueCores.insert(std::make_pair(pkgId, std::make_pair(dieId, coreId)));
        }
    }
    physicalCoresOut = uniqueCores.empty()
        ? logicalCpusOut
        : static_cast<unsigned>(uniqueCores.size());
    return true;
}

bool hasLinuxPiix4I2cAdapter() {
    DIR *dir = ::opendir("/sys/bus/i2c/devices");
    if (!dir) return false;
    bool found = false;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        const std::string name(ent->d_name);
        if (name.size() <= 4u || name.compare(0u, 4u, "i2c-") != 0) continue;
        std::ifstream f(("/sys/bus/i2c/devices/" + name + "/name").c_str());
        std::string line;
        if (f && std::getline(f, line)) {
            if (toLowerAscii(line).find("piix4") != std::string::npos) {
                found = true;
                break;
            }
        }
    }
    ::closedir(dir);
    return found;
}
#endif

// Resolves the primary motherboard SMBus transport for cpufunctions:
// - On AMD hosts: prefers Linux /dev/i2c PIIX4 (`bundle.i2cDev`), then lazily
//   discovers AMD FCH SMBus via `ensureAmdFchSmb(bundle)` — NEVER touches Intel
//   PCH SMBus (`0xefa0` / `bundle.mbSmb`) on AMD platforms!
// - On non-AMD hosts: uses `bundle.mbSmb`.
int resolveCpuFuncPrimarySmbus(const core::R8AmdPlatformContext &ctx,
                               core::R9LiveTransportBundle &bundle,
                               std::uint8_t probeAddr,
                               core::R8SmbusI2cTransport *&smbusOut,
                               std::string &resolvedBusOut,
                               std::string &errOut) {
    smbusOut = nullptr;
    resolvedBusOut.clear();
    errOut.clear();

    if (ctx.isAmd) {
        if (bundle.i2cDev) {
#ifdef __linux__
            const bool i2cCandidate = hasLinuxPiix4I2cAdapter();
#else
            const bool i2cCandidate = true;
#endif
            if (i2cCandidate) {
                core::R8BusStatus diag;
                const core::R8BusProbeStatus st = bundle.i2cDev->probeAddress(probeAddr, &diag);
                if (st == core::R8BusProbeStatus::Hit || st == core::R8BusProbeStatus::Miss) {
                    smbusOut = bundle.i2cDev.get();
                    resolvedBusOut = "i2c-dev";
                    return 0;
                }
            }
        }
        int fchErr = 0;
        if (core::ensureAmdFchSmb(bundle, &fchErr) && bundle.amdFchSmb) {
            smbusOut = bundle.amdFchSmb.get();
            resolvedBusOut = "amd-fch-smb";
            return 0;
        }
        errOut = "AM5/AMD SMBus unavailable (i2c-dev PIIX4 and FCH-SMB discovery failed)";
        return (fchErr != 0) ? fchErr : -ENODEV;
    }

    (void)core::ensureMbSmb(bundle);
    if (bundle.mbSmb) {
        smbusOut = bundle.mbSmb.get();
        resolvedBusOut = "mb-smb";
        return 0;
    }
    errOut = "Motherboard SMBus transport unavailable";
    return -ENODEV;
}

int checkAmdLiveHostOrEmit(const core::R9LiveTransportBundle &bundle,
                           std::ostream &out,
                           const std::string &subcommand,
                           const std::string &op,
                           const Fields &extraFields = Fields()) {
    std::string vendor;
    const int rc = core::r9RequireAmdLiveHost(bundle, &vendor);
    if (rc != 0) {
        const std::string vendorLabel = vendor.empty() ? std::string("unknown") : vendor;
        Fields data = {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)},
            {"cpu_vendor", quote(vendorLabel)}
        };
        if (!op.empty()) {
            data.push_back({"op", quote(op)});
        }
        for (std::size_t i = 0; i < extraFields.size(); ++i) {
            data.push_back(extraFields[i]);
        }
        return r9EmitEnvelope(
            out, kCmdName, 3, -ENODEV,
            "AMD-only " + subcommand + (op.empty() ? std::string() : (" " + op)) +
                " refused on non-AMD host (" + vendorLabel + ")",
            data);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Live AMD SMU Trace Serialization (uses shared core::R8LiveAmdSmuTransport)
// ---------------------------------------------------------------------------
std::string smuTraceJson(const std::vector<core::R8AmdSmuTraceEntry> &trace) {
    std::vector<std::string> items;
    items.reserve(trace.size());
    for (std::size_t i = 0; i < trace.size(); ++i) {
        items.push_back(object({
            {"kind", quote(trace[i].kind)},
            {"cmd", quote(r9HexString(trace[i].cmd, 1u))},
            {"arg", quote(r9HexString(trace[i].arg))},
            {"transport_error", number(static_cast<double>(trace[i].transportError))},
            {"smu_status", quote(r9HexString(trace[i].smuStatus, 1u))},
            {"smu_status_name", quote(core::formatAmdSmuFailureCode(trace[i].smuStatus))},
            {"data", number(static_cast<double>(trace[i].data))}
        }));
    }
    return array(items);
}

int emitCaptureBoardPanel(std::ostream &out,
                          const std::string &subcommand,
                          const std::string &capturePath,
                          const std::map<std::string, std::string> *edits) {
    std::string text;
    std::string readErr;
    const int rrc = r9ReadCaptureFileText(capturePath, text, readErr);
    if (rrc != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, rrc, readErr, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }
    const core::BoardPanelResult res = (edits && !edits->empty())
        ? core::simulateBoardPanelEdit(text, *edits)
        : core::decodeBoardPanelCapture(text);
    const Fields data = {
        {"subcommand", quote(subcommand)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"capture_path", quote(capturePath)},
        {"board", quote(res.board)},
        {"panel", quote(res.panel)},
        {"action", quote(res.action)},
        {"detail", quote(res.detail)},
        {"fields", boardPanelFieldsJson(res.fields)}
    };
    if (res.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, res.error,
                              res.detail.empty() ? r9ErrnoMessage(res.error) : res.detail,
                              data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

void applyContextFlagOverrides(const R9CliOptions &opts,
                               core::R8AmdPlatformContext &ctx,
                               std::uint64_t logicalCpus) {
    if (opts.hasFlag("--strix-halo")) { ctx.isStrixHalo = true; ctx.isGpt = true; ctx.isAmd = true; }
    if (opts.hasFlag("--gpt")) { ctx.isGpt = true; ctx.isAmd = true; }
    if (opts.hasFlag("--shimada")) { ctx.isShimada = true; ctx.isTr5 = true; ctx.isAmd = true; }
    if (opts.hasFlag("--granite")) { ctx.isGranite = true; ctx.isAmd = true; }
    if (opts.hasFlag("--phoenix")) { ctx.isPhoenix = true; ctx.isAmd = true; }
    if (opts.hasFlag("--raphael")) { ctx.isRaphael = true; ctx.isAmd = true; }
    if (opts.hasFlag("--tr5")) { ctx.isTr5 = true; ctx.isAmd = true; }
    if (opts.hasValue("--logical-cpus")) {
        ctx.logicalCpus = static_cast<unsigned>(logicalCpus);
    }
}

// ===========================================================================
// 1. detect (Read-Only)
// ===========================================================================
int runDetect(const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {"--capture", "--action", "--brand", "--mode"};
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("detect")}
        });
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {
                                  {"subcommand", quote("detect")}
                              });
    }

    core::R84S03Mode mode = core::R84S03Mode::SafeHardwareWrite;
    if (!parseS03Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("detect")}
        });
    }

    core::R8AmdPlatformContext ctx;
    bool offline = false;
    bool hwAccessed = false;
    std::uint32_t pciId = 0;

    if (opts.hasValue("--capture")) {
        offline = true;
        std::string text;
        std::string err;
        const int rrc = r9ReadCaptureFileText(opts.getString("--capture"), text, err);
        if (rrc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rrc, err, {
                {"subcommand", quote("detect")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        try {
            core::capture_json::Parser parser(text, kR9MaxCaptureFileBytes, 16384u);
            const core::capture_json::Json root = parser.parse();
            core::capture_json::check(root.kind == core::capture_json::Json::Object,
                                      "Expected JSON object in detect capture");
            const core::capture_json::Json &src = root.has("inputs") ? root.at("inputs") : root;
            core::capture_json::check(src.kind == core::capture_json::Json::Object,
                                      "Expected object in capture inputs");
            if (src.has("pci_id")) {
                pciId = core::capture_json::word(src.at("pci_id"));
            } else {
                const std::uint32_t vid = src.has("vendor_id")
                    ? core::capture_json::uint(src.at("vendor_id"), 0xffffu) : 0x1022u;
                const std::uint32_t did = src.has("device_id")
                    ? core::capture_json::uint(src.at("device_id"), 0xffffu) : 0x14d8u;
                pciId = (did << 16) | (vid & 0xffffu);
            }
            OfflineLowLevelBus bus;
            bus.pci32[OfflineLowLevelBus::pciKey(0u, 0u, 0u, 0x00u)] = pciId;
            if (src.has("cpuid_1_eax")) {
                core::CpuIdReply r1;
                r1.words[0] = core::capture_json::word(src.at("cpuid_1_eax"));
                bus.cpuidLeaves[0x00000001u] = r1;
            }
            const int drc = core::detectAmdPlatformContext(bus, ctx);
            if (drc != 0) {
                return r9EmitEnvelope(out, kCmdName, 3, drc, r9ErrnoMessage(drc), {
                    {"subcommand", quote("detect")},
                    {"offline", boolean(true)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            if (src.has("cpu_brand") && src.at("cpu_brand").kind == core::capture_json::Json::String) {
                ctx.cpuBrand = src.at("cpu_brand").text;
            }
            if (src.has("physical_cores")) {
                ctx.physicalCores = core::capture_json::uint(src.at("physical_cores"), 512u);
                if (ctx.isAmd) {
                    const bool eightCoreCcx = ctx.isGranite || ctx.isRaphael || ctx.isShimada ||
                                              ctx.isStrixHalo || ctx.isGpt || ctx.isPhoenix ||
                                              ctx.familyType >= 0x19u;
                    ctx.ccxCount = eightCoreCcx
                        ? std::max(1u, (ctx.physicalCores + 7u) / 8u)
                        : std::max(1u, (ctx.physicalCores + 3u) / 4u);
                } else {
                    ctx.ccxCount = 0u;
                }
            }
            if (src.has("logical_cpus")) {
                ctx.logicalCpus = core::capture_json::uint(src.at("logical_cpus"), 1024u);
            }
            if (src.has("ccx_count")) {
                ctx.ccxCount = core::capture_json::uint(src.at("ccx_count"), 128u);
            }
            if (src.has("l3_per_ccd_bytes")) {
                ctx.l3PerCcdBytes = core::capture_json::uint(src.at("l3_per_ccd_bytes"), 0xffffffffu);
                static constexpr std::uint64_t kX3dMin = UINT64_C(96) * UINT64_C(1024) * UINT64_C(1024);
                ctx.l3TotalBytes = ctx.l3PerCcdBytes * static_cast<std::uint64_t>(std::max(1u, ctx.ccxCount));
                ctx.isX3d = (ctx.l3PerCcdBytes >= kX3dMin);
                ctx.isDualX3d = (ctx.ccxCount >= 2u && ctx.l3PerCcdBytes >= kX3dMin);
            }
            if (src.has("l3_total_bytes")) {
                ctx.l3TotalBytes = core::capture_json::uint(src.at("l3_total_bytes"), 0xffffffffu);
            }
            if (src.has("is_x3d") && src.at("is_x3d").kind == core::capture_json::Json::Boolean) {
                ctx.isX3d = (src.at("is_x3d").text == "true");
            }
            if (src.has("is_dual_x3d") && src.at("is_dual_x3d").kind == core::capture_json::Json::Boolean) {
                ctx.isDualX3d = (src.at("is_dual_x3d").text == "true");
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, kCmdName, 3, -EINVAL, ex.what(), {
                {"subcommand", quote("detect")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else {
        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int hrc = hw.acquire(bundle, &hwErr);
        if (hrc != 0 || !bundle.hasLowLevel()) {
            const int err = (hrc != 0) ? hrc : -ENODEV;
            return r9EmitEnvelope(out, kCmdName, 3, err,
                                  hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                      {"subcommand", quote("detect")},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        hwAccessed = true;
        const int drc = core::detectAmdPlatformContext(*bundle.lowLevel, ctx);
        if (drc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, drc, r9ErrnoMessage(drc), {
                {"subcommand", quote("detect")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
        (void)bundle.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, pciId);
#ifdef __linux__
        unsigned osLogical = 0u;
        unsigned osPhysical = 0u;
        if (readLinuxCpuTopology("/sys/devices/system/cpu", osLogical, osPhysical) &&
            osLogical > 0u) {
            ctx.logicalCpus = osLogical;
            ctx.physicalCores = (osPhysical > 0u) ? osPhysical : osLogical;
            if (ctx.isAmd) {
                const bool eightCoreCcx = ctx.isGranite || ctx.isRaphael || ctx.isShimada ||
                                          ctx.isStrixHalo || ctx.isGpt || ctx.isPhoenix ||
                                          ctx.familyType >= 0x19u;
                ctx.ccxCount = eightCoreCcx
                    ? std::max(1u, (ctx.physicalCores + 7u) / 8u)
                    : std::max(1u, (ctx.physicalCores + 3u) / 4u);
            } else {
                ctx.ccxCount = 0u;
            }
        }
#endif
    }

    if (opts.hasValue("--brand")) {
        ctx.cpuBrand = opts.getString("--brand");
    }

    std::string launchJson = "null";
    if (opts.hasValue("--action")) {
        const core::R8MainWindowLaunchResult lr =
            core::evaluateMainWindowS03Launch(ctx, opts.getString("--action"), mode);
        launchJson = object({
            {"action", quote(opts.getString("--action"))},
            {"error", number(static_cast<double>(lr.error))},
            {"target_panel", quote(lr.targetPanel)},
            {"visible_in_menu", boolean(lr.visibleInMenu)},
            {"launched", boolean(lr.launched)},
            {"prealloc_leak_witnessed", boolean(lr.preallocLeakWitnessed)},
            {"warning_title", quote(lr.warningTitle)},
            {"warning_text", quote(lr.warningText)}
        });
    }

    const Fields data = {
        {"subcommand", quote("detect")},
        {"offline", boolean(offline)},
        {"hardware_accessed", boolean(hwAccessed)},
        {"mode", quote(s03ModeName(mode))},
        {"pci_id", quote(r9HexString(pciId, 4u))},
        {"is_amd", boolean(ctx.isAmd)},
        {"is_strix_halo", boolean(ctx.isStrixHalo)},
        {"is_gpt", boolean(ctx.isGpt)},
        {"is_shimada", boolean(ctx.isShimada)},
        {"is_granite", boolean(ctx.isGranite)},
        {"is_phoenix", boolean(ctx.isPhoenix)},
        {"is_raphael", boolean(ctx.isRaphael)},
        {"is_tr5", boolean(ctx.isTr5)},
        {"cpu_family", number(static_cast<double>(ctx.familyType))},
        {"cpu_model", number(static_cast<double>(ctx.cpuModel))},
        {"logical_cpus", number(static_cast<double>(ctx.logicalCpus))},
        {"physical_cores", number(static_cast<double>(ctx.physicalCores))},
        {"ccx_count", number(static_cast<double>(ctx.ccxCount))},
        {"l3_per_ccd_bytes", number(static_cast<double>(ctx.l3PerCcdBytes))},
        {"l3_total_bytes", number(static_cast<double>(ctx.l3TotalBytes))},
        {"is_x3d", boolean(ctx.isX3d)},
        {"is_dual_x3d", boolean(ctx.isDualX3d)},
        {"cpu_brand", quote(ctx.cpuBrand)},
        {"known_raphael_sku", boolean(core::isKnownRaphaelBrandSku(ctx.cpuBrand))},
        {"known_granite_sku", boolean(core::isKnownGraniteBrandSku(ctx.cpuBrand))},
        {"launch_audit", launchJson}
    };
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ===========================================================================
// 2. strix-pm (Read-Only)
// ===========================================================================
int runStrixPm(const std::vector<std::string> &args,
               std::ostream &out,
               const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {
        "--capture", "--base", "--cores", "--layout-version", "--mode"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("strix-pm")},
            {"same_boot_verified", boolean(false)},
            {"physical_unit_verified", boolean(false)}
        });
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {
                                  {"subcommand", quote("strix-pm")},
                                  {"same_boot_verified", boolean(false)},
                                  {"physical_unit_verified", boolean(false)}
                              });
    }

    core::R84S03Mode mode = core::R84S03Mode::SafeHardwareWrite;
    if (!parseS03Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("strix-pm")},
            {"same_boot_verified", boolean(false)},
            {"physical_unit_verified", boolean(false)}
        });
    }

    std::uint64_t numCores = 16u;
    std::uint64_t layoutVer = 0u;
    std::uint64_t pmBase = 0u;
    const bool hasCapture = opts.hasValue("--capture");

    if (!opts.getUInt64("--cores", numCores, parseErr, 256u, false, 16u) ||
        numCores == 0u ||
        !opts.getHex64("--layout-version", layoutVer, parseErr, 0xffffffffu, false, 0u) ||
        !opts.getHex64("--base", pmBase, parseErr, ~static_cast<std::uint64_t>(0), !hasCapture, 0u)) {
        if (parseErr.empty()) parseErr = "Invalid --cores (must be 1..256)";
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("strix-pm")},
            {"same_boot_verified", boolean(false)},
            {"physical_unit_verified", boolean(false)}
        });
    }

    core::R8StrixHaloPmSnapshot snap;
    bool hwAccessed = false;
    int rc = 0;

    if (hasCapture) {
        std::string text;
        std::string readErr;
        const int rrc = r9ReadCaptureFileText(opts.getString("--capture"), text, readErr);
        if (rrc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rrc, readErr, {
                {"subcommand", quote("strix-pm")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"same_boot_verified", boolean(false)},
                {"physical_unit_verified", boolean(false)}
            });
        }
        try {
            core::capture_json::Parser parser(text, kR9MaxCaptureFileBytes, 65536u);
            const core::capture_json::Json root = parser.parse();
            core::capture_json::check(root.kind == core::capture_json::Json::Object,
                                      "Expected JSON object in strix-pm capture");
            const core::capture_json::Json &src = root.has("inputs") ? root.at("inputs") : root;
            core::capture_json::check(src.kind == core::capture_json::Json::Object,
                                      "Expected JSON inputs object");
            if (src.has("mode") && !opts.hasValue("--mode")) {
                core::capture_json::check(src.at("mode").kind == core::capture_json::Json::String,
                                          "Expected string mode");
                if (src.at("mode").text == "replay") mode = core::R84S03Mode::FaithfulElfReplay;
                else if (src.at("mode").text == "safe") mode = core::R84S03Mode::SafeHardwareWrite;
                else core::capture_json::check(false, "Invalid capture mode");
            }
            if (src.has("num_cores") && !opts.hasValue("--cores")) {
                numCores = core::capture_json::uint(src.at("num_cores"), 256u);
            }
            if (src.has("layout_version") && !opts.hasValue("--layout-version")) {
                layoutVer = core::capture_json::uint(src.at("layout_version"), 0xffffffffu);
            }
            const core::capture_json::Json &words = src.at("pm_words");
            core::capture_json::check(words.kind == core::capture_json::Json::Object,
                                      "Expected pm_words object");
            OfflineLowLevelBus bus;
            for (std::map<std::string, core::capture_json::Json>::const_iterator it = words.members.begin();
                 it != words.members.end(); ++it) {
                std::uint64_t off = 0;
                core::capture_json::check(R9CliOptions::parseHex64(it->first, off, 0xfffffffcu),
                                          "Invalid PM word hex offset");
                std::uint32_t bits = 0;
                if (it->second.kind == core::capture_json::Json::String) {
                    bits = core::capture_json::word(it->second);
                } else if (it->second.kind == core::capture_json::Json::Number) {
                    double dv = 0.0;
                    core::capture_json::check(R9CliOptions::parseDouble(it->second.text, dv),
                                              "Invalid numeric PM word");
                    const float fv = static_cast<float>(dv);
                    std::memcpy(&bits, &fv, sizeof(float));
                } else {
                    core::capture_json::check(false, "PM word must be hex string or float number");
                }
                bus.mmio32[off] = bits;
            }
            rc = core::readStrixHaloPmTable(bus, 0u, static_cast<unsigned>(numCores),
                                            mode, snap, static_cast<std::uint32_t>(layoutVer));
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, kCmdName, 3, -EINVAL, ex.what(), {
                {"subcommand", quote("strix-pm")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"same_boot_verified", boolean(false)},
                {"physical_unit_verified", boolean(false)}
            });
        }
    } else {
        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int hrc = hw.acquire(bundle, &hwErr);
        if (hrc != 0 || !bundle.hasLowLevel()) {
            const int err = (hrc != 0) ? hrc : -ENODEV;
            return r9EmitEnvelope(out, kCmdName, 3, err,
                                  hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                      {"subcommand", quote("strix-pm")},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)},
                                      {"same_boot_verified", boolean(false)},
                                      {"physical_unit_verified", boolean(false)}
                                  });
        }
        const int amdRc = checkAmdLiveHostOrEmit(
            bundle, out, "strix-pm", std::string(),
            {
                {"same_boot_verified", boolean(false)},
                {"physical_unit_verified", boolean(false)}
            });
        if (amdRc != 0) return amdRc;
        hwAccessed = true;
        rc = core::readStrixHaloPmTable(*bundle.lowLevel, pmBase, static_cast<unsigned>(numCores),
                                        mode, snap, static_cast<std::uint32_t>(layoutVer));
    }

    if (rc != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, rc, r9ErrnoMessage(rc), {
            {"subcommand", quote("strix-pm")},
            {"offline", boolean(hasCapture)},
            {"hardware_accessed", boolean(hwAccessed)},
            {"same_boot_verified", boolean(false)},
            {"physical_unit_verified", boolean(false)}
        });
    }

    const core::R8AmdAm3View view = core::projectAmdAm3View(snap);
    const std::string groupCounts = object({
        {"power_thermal_rails", number(static_cast<double>(snap.powerThermalRails.size()))},
        {"vdd_ccd_telemetry", number(static_cast<double>(snap.vddCcdTelemetry.size()))},
        {"soc_telemetry", number(static_cast<double>(snap.socTelemetry.size()))},
        {"residency_throttle", number(static_cast<double>(snap.residencyThrottle.size()))},
        {"voltage_limits", number(static_cast<double>(snap.voltageLimits.size()))},
        {"df_pstates_fabric", number(static_cast<double>(snap.dfPstatesFabric.size()))},
        {"clocks_target", number(static_cast<double>(snap.clocksTarget.size()))},
        {"clocks_actual", number(static_cast<double>(snap.clocksActual.size()))},
        {"gfx_dpm", number(static_cast<double>(snap.gfxDpm.size()))},
        {"npuclk_dpm", number(static_cast<double>(snap.npuclkDpm.size()))},
        {"peak_aggregate", number(static_cast<double>(snap.peakAggregate.size()))},
        {"per_ccx", number(static_cast<double>(snap.perCcx.size()))},
        {"per_core_rows", number(static_cast<double>(snap.perCore.size()))},
        {"per_core_cols", number(static_cast<double>(snap.perCore.empty() ? 0u : snap.perCore[0].size()))}
    });

    const std::string am3Json = object({
        {"is_dual_rail_strix_halo", boolean(view.isDualRailStrixHalo)},
        {"same_boot_verified", boolean(false)},
        {"physical_unit_verified", boolean(false)},
        {"rail_labels", stringVectorJson(view.railLabels)},
        {"rail_values", floatVectorJson(view.railValues)},
        {"throttle_count", number(static_cast<double>(view.throttleResidencies.size()))},
        {"throttle_cap", number(static_cast<double>(core::R8AmdAm3View::kThrottleCap))},
        {"throttle_residencies", floatVectorJson(view.throttleResidencies)}
    });

    const Fields data = {
        {"subcommand", quote("strix-pm")},
        {"offline", boolean(hasCapture)},
        {"hardware_accessed", boolean(hwAccessed)},
        {"mode", quote(s03ModeName(mode))},
        {"is_strix_halo", boolean(snap.isStrixHalo)},
        {"same_boot_verified", boolean(false)},
        {"physical_unit_verified", boolean(false)},
        {"version_stored_in_ctor", boolean(snap.versionStoredInCtor)},
        {"table_version", quote(r9HexString(snap.tableVersion, 4u))},
        {"num_cores", number(static_cast<double>(numCores))},
        {"group_counts", groupCounts},
        {"am3_view", am3Json}
    };
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ===========================================================================
// 3. cpufunctions (Read ops without --apply; Write ops require --apply)
// ===========================================================================
int runCpuFunctions(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--per-core", "--thm", "--set-vid", "--flag",
        "--enable", "--disable", "--cpb-disable", "--current-state",
        "--strix-halo", "--gpt", "--shimada", "--granite", "--phoenix", "--raphael", "--tr5"
    };
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode", "--preset", "--value", "--ccd", "--ccx",
        "--core", "--freq-mhz", "--vid-mv", "--offset-mhz", "--subpanel",
        "--combo-idx", "--cmd-hex", "--arg", "--hotkey", "--quadrants",
        "--ccx-count", "--ccx-mhz", "--backend", "--target-mhz", "--current-mhz",
        "--pstate", "--fid", "--did", "--vid", "--bus", "--dev", "--fn", "--reg",
        "--bit-pos", "--bit-width", "--port", "--addr", "--rail-kind", "--dram-mv",
        "--tab", "--status", "--logical-cpus", "--flush-words", "--raw-list", "--edits",
        "--ppt", "--tdc", "--edc", "--thm-c", "--fmax", "--scalar", "--idd", "--vrm-type"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("cpufunctions")}
        });
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {
                                  {"subcommand", quote("cpufunctions")}
                              });
    }

    core::R84S03Mode mode = core::R84S03Mode::SafeHardwareWrite;
    if (!parseS03Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("cpufunctions")}
        });
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") &&
            !parseKeyValueEdits(opts.getString("--edits"), edits, parseErr)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("cpufunctions")}
            });
        }
        return emitCaptureBoardPanel(out, "cpufunctions", opts.getString("--capture"),
                                     edits.empty() ? nullptr : &edits);
    }

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "smn-list")));
    const bool isReadOnlyOp =
        (op == "smn-list" || op == "bclk-read" || op == "smbus-read" ||
         op == "perfbias-list" || op == "tab-refresh" || op == "dram-encode" ||
         op == "smu-error-name" || op == "ccx-profile-parse" || op == "imax-warn");
    const bool isWriteOp =
        (op == "tdc-thm" || op == "limits" || op == "oc-enable3" ||
         op == "curve-opt" || op == "fmax" || op == "dynamic-mem" ||
         op == "one-core" || op == "mailbox" || op == "hotkey" || op == "perfbias" ||
         op == "skew" || op == "ccx-profile" || op == "bclk-write" || op == "pstate" ||
         op == "smuio" || op == "smbus-write" || op == "dram-mv");

    if (!isReadOnlyOp && !isWriteOp) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unknown cpufunctions --op: " + op, {
                                  {"subcommand", quote("cpufunctions")}
                              });
    }

    if (isWriteOp) {
        std::string applyErr;
        if (r9RequireApplyFlag(opts, "r9-amd-oc cpufunctions " + op, applyErr) != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, applyErr, {
                {"subcommand", quote("cpufunctions")},
                {"op", quote(op)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    // Pure offline read-only cpufunctions helpers (never touch hardware).
    if (op == "smn-list") {
        std::vector<std::string> raw;
        if (opts.hasValue("--raw-list")) {
            raw = splitChar(opts.getString("--raw-list"), ',');
        } else {
            raw.push_back("PPT Limit");
            raw.push_back("GfxVidMargin");
            raw.push_back("TDC Limit");
        }
        const std::vector<std::string> filtered = core::buildCpuFunctionsSmnCmdList(raw);
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("cpufunctions")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"commands", stringVectorJson(filtered)},
            {"count", number(static_cast<double>(filtered.size()))}
        });
    }

    if (op == "dram-encode") {
        std::uint64_t mv = 0;
        if (!opts.getUInt64("--dram-mv", mv, parseErr, 5000u, true, 1200u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("cpufunctions")},
                {"op", quote(op)}
            });
        }
        const std::uint8_t enc = core::encodeAsusAmdDramVoltageMv(static_cast<std::uint32_t>(mv));
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("cpufunctions")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"dram_mv", number(static_cast<double>(mv))},
            {"encoded_byte", number(static_cast<double>(enc))},
            {"encoded_hex", quote(r9HexString(enc, 1u))}
        });
    }

    if (op == "smu-error-name") {
        std::uint64_t st = 0;
        if (!opts.getHex64("--status", st, parseErr, 0xffu, true, 1u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("cpufunctions")},
                {"op", quote(op)}
            });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("cpufunctions")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"status", quote(r9HexString(st, 1u))},
            {"name", quote(core::formatAmdSmuFailureCode(static_cast<std::uint8_t>(st)))}
        });
    }

    if (op == "tab-refresh") {
        std::int64_t tab = 0;
        if (!opts.getInt64("--tab", tab, parseErr, 0, 15, false, 7)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("cpufunctions")},
                {"op", quote(op)}
            });
        }
        const core::CpuFunctionsStatus st = core::dispatchCpuFunctionsTabRefresh(static_cast<int>(tab), mode);
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("cpufunctions")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(s03ModeName(mode))},
            {"tab", number(static_cast<double>(tab))},
            {"applied_actions", stringVectorJson(st.appliedActions)},
            {"legacy_quirk_witnessed", boolean(st.legacyQuirkWitnessed)},
            {"legacy_quirk_id", quote(st.legacyQuirkId)}
        });
    }

    if (op == "perfbias-list") {
        core::PerfBiasPreset preset = core::PerfBiasPreset::Defaults;
        const std::string presetText = opts.getString("--preset", "Defaults");
        if (!parsePerfBiasPresetName(presetText, preset)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Unknown Perf Bias preset: " + presetText, {
                                      {"subcommand", quote("cpufunctions")},
                                      {"op", quote(op)}
                                  });
        }
        core::R8AmdPlatformContext ctx;
        applyContextFlagOverrides(opts, ctx, 16u);
        bool needsFlush = false;
        const std::vector<core::PerfBiasMsrWrite> seq =
            core::perfBiasMsrSequence(ctx, preset, needsFlush, mode);
        std::vector<std::string> items;
        items.reserve(seq.size());
        for (std::size_t i = 0; i < seq.size(); ++i) {
            items.push_back(object({
                {"msr", quote(r9HexString(seq[i].msr, 4u))},
                {"value", quote(r9HexString(seq[i].value, 8u))}
            }));
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("cpufunctions")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"preset", quote(presetText)},
            {"needs_x3d_flush", boolean(needsFlush)},
            {"msr_count", number(static_cast<double>(seq.size()))},
            {"msr_sequence", array(items)}
        });
    }

    if (op == "ccx-profile-parse") {
        if (!opts.hasValue("--ccx-mhz")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Missing required option: --ccx-mhz", {
                                      {"subcommand", quote("cpufunctions")},
                                      {"op", quote(op)}
                                  });
        }
        const std::vector<std::string> lines = splitChar(opts.getString("--ccx-mhz"), ',');
        std::array<int, 16> parsed{{}};
        const int prc = core::parseCcxProfileLines(lines, mode, parsed);
        if (prc != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, prc, "Invalid CCX profile list", {
                {"subcommand", quote("cpufunctions")},
                {"op", quote(op)}
            });
        }
        const std::vector<std::string> serialized = core::serializeCcxProfileLines(parsed);
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("cpufunctions")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(s03ModeName(mode))},
            {"ccx_mhz", intArray16Json(parsed)},
            {"serialized_lines", stringVectorJson(serialized)}
        });
    }

    // Validate op-specific parameters BEFORE acquiring live hardware!
    std::uint64_t logicalCpus = 16u;
    std::uint64_t flushWords = 4096u;
    if (!opts.getUInt64("--logical-cpus", logicalCpus, parseErr, 512u, false, 16u) ||
        logicalCpus == 0u ||
        !opts.getUInt64("--flush-words", flushWords, parseErr, core::kAmdX3dFlushSafeMaxWords, false, 4096u) ||
        flushWords == 0u) {
        if (parseErr.empty()) parseErr = "Invalid --logical-cpus or --flush-words";
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("cpufunctions")},
            {"op", quote(op)}
        });
    }

    std::uint64_t uValue = 0, offsetMhz = 0, argVal = 0, dramMv = 0, addrVal = 0, regVal = 0;
    std::uint64_t busNum = 0, devNum = 0, fnNum = 0, bitPos = 0, bitWidth = 1;
    std::uint64_t pstateIdx = 0, fidVal = 0x80u, didVal = 8u, vidVal = 0x40u;
    std::uint64_t pptVal = 0, tdcVal = 0, edcVal = 0, thmCVal = 0, fmaxLimVal = 0, scalarLimVal = 0, vrmTypeVal = 0x781u;
    std::int64_t sValue = 0, ccd = 0, ccx = 0, coreIdx = 0, freqMhz = 0, vidMv = 0, iddVal = -1;
    std::int64_t subpanel = 0, comboIdx = 0, backendMode = 0, portIdx = 0, railKind = 0;
    std::uint64_t ccxCount = 4u;
    double targetMhz = 100.0, currentMhz = 100.0;
    core::PerfBiasPreset pbPreset = core::PerfBiasPreset::Defaults;
    core::AmdHotkeyId hotkeyId = core::AmdHotkeyId::AltA;
    std::array<int, 4> quads{{0, 0, 0, 0}};
    std::array<int, 16> ccxProf{{}};
    std::string cmdHex = opts.getString("--cmd-hex");

    if (op == "tdc-thm") {
        if (!opts.getUInt64("--value", uValue, parseErr, 0xffffffffu, true, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "limits") {
        if (!opts.hasValue("--ppt") && !opts.hasValue("--tdc") &&
            !opts.hasValue("--edc") && !opts.hasValue("--thm-c") &&
            !opts.hasValue("--fmax") && !opts.hasValue("--scalar")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "limits requires at least one of --ppt, --tdc, --edc, --thm-c, --fmax, --scalar",
                                  {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
        if (!opts.getUInt64("--ppt", pptVal, parseErr, 4000000u, false, 0u) ||
            !opts.getUInt64("--tdc", tdcVal, parseErr, 4000000u, false, 0u) ||
            !opts.getUInt64("--edc", edcVal, parseErr, 4000000u, false, 0u) ||
            !opts.getUInt64("--thm-c", thmCVal, parseErr, 255u, false, 0u) ||
            !opts.getUInt64("--fmax", fmaxLimVal, parseErr, 10000u, false, 0u) ||
            !opts.getUInt64("--scalar", scalarLimVal, parseErr, 100000u, false, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "imax-warn") {
        if (!opts.getHex64("--vrm-type", vrmTypeVal, parseErr, 0xffffu, false, 0x781u) ||
            !opts.getHex64("--addr", addrVal, parseErr, 0xffu, false, 0x88u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "oc-enable3") {
        // No extra parameters required; dispatches on platform flags.
    } else if (op == "curve-opt") {
        if (!opts.getInt64("--value", sValue, parseErr, -100, 100, true, 0) ||
            !opts.getInt64("--ccd", ccd, parseErr, 0, 15, false, 0) ||
            !opts.getInt64("--core", coreIdx, parseErr, 0, 15, false, 0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "fmax") {
        if (!opts.getUInt64("--offset-mhz", offsetMhz, parseErr, 10000u, true, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "one-core") {
        if (!opts.getInt64("--ccd", ccd, parseErr, 0, 15, false, 0) ||
            !opts.getInt64("--ccx", ccx, parseErr, 0, 15, false, 0) ||
            !opts.getInt64("--core", coreIdx, parseErr, 0, 15, false, 0) ||
            !opts.getInt64("--freq-mhz", freqMhz, parseErr, 1, 10000, true, 0) ||
            !opts.getInt64("--vid-mv", vidMv, parseErr, 0, 2500, opts.hasFlag("--set-vid"), 0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "mailbox") {
        if (!opts.getInt64("--subpanel", subpanel, parseErr, 0, 3, true, 0) ||
            !opts.getInt64("--combo-idx", comboIdx, parseErr, 0, 255, false, 0) ||
            !opts.getUInt64("--arg", argVal, parseErr, ~static_cast<std::uint64_t>(0), false, 0u) ||
            !opts.getInt64("--ccd", ccd, parseErr, 0, 15, false, 0) ||
            !opts.getInt64("--ccx", ccx, parseErr, 0, 15, false, 0) ||
            !opts.getInt64("--core", coreIdx, parseErr, 0, 15, false, 0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "hotkey") {
        const std::string hk = toLowerAscii(trimAscii(opts.getString("--hotkey", "alt-a")));
        if (hk == "alt-a" || hk == "alta") hotkeyId = core::AmdHotkeyId::AltA;
        else if (hk == "alt-b" || hk == "altb") hotkeyId = core::AmdHotkeyId::AltB;
        else if (hk == "alt-c" || hk == "altc") hotkeyId = core::AmdHotkeyId::AltC;
        else {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Invalid --hotkey (alt-a|alt-b|alt-c)",
                                  {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
        if (!opts.getInt64("--freq-mhz", freqMhz, parseErr, 1, 10000, true, 0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "perfbias") {
        const std::string presetText = opts.getString("--preset", "Defaults");
        if (!parsePerfBiasPresetName(presetText, pbPreset)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Unknown Perf Bias preset: " + presetText,
                                  {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "skew") {
        if (!opts.hasValue("--quadrants") ||
            !opts.getUInt64("--ccx-count", ccxCount, parseErr, 16u, false, 4u) ||
            ccxCount == 0u) {
            if (parseErr.empty()) parseErr = "Missing --quadrants or invalid --ccx-count (1..16)";
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
        std::vector<int> qv;
        if (!parseIntCsv(opts.getString("--quadrants"), qv, 0, 10000, parseErr) || qv.size() != 4u) {
            if (parseErr.empty()) parseErr = "--quadrants must specify exactly 4 comma-separated MHz integers";
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
        for (std::size_t i = 0; i < 4u; ++i) quads[i] = qv[i];
    } else if (op == "ccx-profile") {
        if (!opts.hasValue("--ccx-mhz")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --ccx-mhz",
                                  {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
        const std::vector<std::string> lines = splitChar(opts.getString("--ccx-mhz"), ',');
        if (core::parseCcxProfileLines(lines, mode, ccxProf) != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Invalid --ccx-mhz profile",
                                  {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "bclk-read") {
        if (!opts.getInt64("--backend", backendMode, parseErr, 0, 2, false, 0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "bclk-write") {
        if (!opts.getInt64("--backend", backendMode, parseErr, 0, 2, false, 0) ||
            !opts.getDouble("--target-mhz", targetMhz, parseErr, 1.0, 500.0, true, 100.0) ||
            !opts.getDouble("--current-mhz", currentMhz, parseErr, 0.0, 500.0, false, 100.0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "pstate") {
        if (opts.hasFlag("--enable") && opts.hasFlag("--disable")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Conflicting options: --enable and --disable",
                                  {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
        if (!opts.getUInt64("--pstate", pstateIdx, parseErr, 7u, false, 0u) ||
            !opts.getUInt64("--fid", fidVal, parseErr, 0xfffu, false, 0x80u) ||
            !opts.getUInt64("--did", didVal, parseErr, 0x3fu, false, 8u) ||
            !opts.getUInt64("--vid", vidVal, parseErr, 0x1ffu, false, 0x40u) ||
            (opts.hasValue("--vid-mv") &&
             !opts.getInt64("--vid-mv", vidMv, parseErr, 700, 2400, true, 0)) ||
            (opts.hasValue("--idd") &&
             !opts.getInt64("--idd", iddVal, parseErr, 0, 255, true, -1)) ||
            (opts.hasValue("--freq-mhz") &&
             !opts.getInt64("--freq-mhz", freqMhz, parseErr, 1, 20475, true, 0))) {
            if (parseErr.empty()) parseErr = "Invalid P-State parameters";
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "smuio") {
        if (!opts.hasValue("--value") ||
            !opts.getUInt64("--bus", busNum, parseErr, 255u, false, 0u) ||
            !opts.getUInt64("--dev", devNum, parseErr, 31u, false, 0u) ||
            !opts.getUInt64("--fn", fnNum, parseErr, 7u, false, 0u) ||
            !opts.getHex64("--reg", regVal, parseErr, 0xfffu, true, 0u) ||
            !opts.getUInt64("--bit-pos", bitPos, parseErr, 31u, false, 0u) ||
            !opts.getUInt64("--bit-width", bitWidth, parseErr, 32u, false, 1u)) {
            if (parseErr.empty()) parseErr = "Missing required option: --value";
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "smbus-read" || op == "smbus-write") {
        if (!opts.getInt64("--port", portIdx, parseErr, 0, 1, false, 0) ||
            !opts.getHex64("--addr", addrVal, parseErr, 0xffu, true, 0u) ||
            !opts.getHex64("--reg", regVal, parseErr, 0xffu, true, 0u) ||
            (op == "smbus-write" && !opts.getUInt64("--value", uValue, parseErr, 0xffu, true, 0u))) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    } else if (op == "dram-mv") {
        if (!opts.getInt64("--rail-kind", railKind, parseErr, 0, 2, false, 0) ||
            !opts.getUInt64("--dram-mv", dramMv, parseErr, 5000u, true, 1200u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {{"subcommand", quote("cpufunctions")}, {"op", quote(op)}});
        }
    }

    // Acquire live hardware ONLY after all validation & --apply gate pass.
    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int hrc = hw.acquire(bundle, &hwErr);
    if (hrc != 0 || !bundle.hasLowLevel()) {
        const int err = (hrc != 0) ? hrc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, err,
                              hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                  {"subcommand", quote("cpufunctions")},
                                  {"op", quote(op)},
                                  {"offline", boolean(false)},
                                  {"hardware_accessed", boolean(false)}
                              });
    }
    const int amdRc = checkAmdLiveHostOrEmit(bundle, out, "cpufunctions", op);
    if (amdRc != 0) return amdRc;

    core::R8AmdPlatformContext ctx;
    (void)core::detectAmdPlatformContext(*bundle.lowLevel, ctx);
    applyContextFlagOverrides(opts, ctx, logicalCpus);
    core::R8LiveAmdSmuTransport smu(*bundle.lowLevel, ctx, mode, static_cast<std::size_t>(flushWords));

    if (op == "bclk-read") {
        double mhz = 0.0;
        const int rc = core::readFchBclk(static_cast<int>(backendMode), *bundle.lowLevel,
                                         bundle.ecSmbus.get(), mode, mhz, ctx.logicalCpus);
        if (rc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rc, r9ErrnoMessage(rc), {
                {"subcommand", quote("cpufunctions")},
                {"op", quote(op)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("cpufunctions")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"backend", number(static_cast<double>(backendMode))},
            {"bclk_mhz", number(mhz)}
        });
    }

    if (op == "smbus-read" || op == "smbus-write") {
        // On AMD hosts port 0 routes through AM5 i2c-dev -> ensureAmdFchSmb (never Intel 0xefa0).
        core::R8SmbusI2cTransport *smb0 = nullptr;
        core::R8SmbusI2cTransport *smb1 = bundle.ecSmbus.get();
        std::string resolvedBus;
        std::string smbErr;
        if (portIdx == 0) {
            const int brc = resolveCpuFuncPrimarySmbus(
                ctx, bundle, static_cast<std::uint8_t>(addrVal), smb0, resolvedBus, smbErr);
            if (brc != 0 || !smb0) {
                const int err = (brc != 0) ? brc : -ENODEV;
                return r9EmitEnvelope(out, kCmdName, 3, err,
                                      smbErr.empty() ? "SMBus transport unavailable" : smbErr, {
                                          {"subcommand", quote("cpufunctions")},
                                          {"op", quote(op)},
                                          {"offline", boolean(false)},
                                          {"hardware_accessed", boolean(false)}
                                      });
            }
        } else {
            if (!smb1) {
                return r9EmitEnvelope(out, kCmdName, 3, -ENODEV, "EC-SMBus transport unavailable", {
                    {"subcommand", quote("cpufunctions")},
                    {"op", quote(op)},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(false)}
                });
            }
            resolvedBus = "ec-smbus";
        }
        if (!smb0) smb0 = smb1;
        if (!smb1) smb1 = smb0;
        std::uint8_t byteVal = static_cast<std::uint8_t>(uValue & 0xffu);
        const core::CpuFunctionsStatus st = core::applyCpuSmbusPortOp(
            static_cast<int>(portIdx), (op == "smbus-write"),
            static_cast<std::uint8_t>(addrVal), static_cast<std::uint8_t>(regVal),
            byteVal, *smb0, *smb1, mode);
        const Fields data = {
            {"subcommand", quote("cpufunctions")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"port", number(static_cast<double>(portIdx))},
            {"resolved_bus", quote(resolvedBus)},
            {"addr", quote(r9HexString(addrVal, 1u))},
            {"reg", quote(r9HexString(regVal, 1u))},
            {"value", number(static_cast<double>(byteVal))},
            {"value_hex", quote(r9HexString(byteVal, 1u))},
            {"applied_actions", stringVectorJson(st.appliedActions)}
        };
        if (st.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, st.error, r9ErrnoMessage(st.error), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "imax-warn") {
        if (!bundle.ecSmbus) {
            return r9EmitEnvelope(out, kCmdName, 3, -ENODEV, "EC-SMBus transport unavailable", {
                {"subcommand", quote("cpufunctions")},
                {"op", quote(op)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(false)}
            });
        }
        const core::PerCcxOcImaxWarnResult wr = core::readPerCcxOcImaxRailWarn(
            ctx, static_cast<std::uint16_t>(vrmTypeVal), static_cast<std::uint8_t>(addrVal),
            *bundle.ecSmbus, bundle.ec.get());
        const Fields data = {
            {"subcommand", quote("cpufunctions")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"vrm_supported", boolean(wr.vrmSupported)},
            {"dual_rail", boolean(wr.dualRail)},
            {"rail0_label", quote(wr.rail0Label)},
            {"rail0_addr", quote(r9HexString(wr.rail0Addr, 1u))},
            {"rail1_addr", quote(r9HexString(wr.rail1Addr, 1u))},
            {"primary_warn_a", number(wr.primaryWarnA)},
            {"rail0_warn_a", number(wr.rail0WarnA)},
            {"rail1_warn_a", number(wr.rail1WarnA)},
            {"applied_actions", stringVectorJson(wr.appliedActions)}
        };
        if (wr.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, wr.error, r9ErrnoMessage(wr.error), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    core::CpuFunctionsStatus st;
    bool dynState = opts.hasFlag("--current-state");
    std::string dramResolvedBus;
    if (op == "tdc-thm") {
        st = core::applyPerCcxOcTdcThm(ctx, opts.hasFlag("--thm"),
                                       static_cast<std::uint32_t>(uValue), smu);
    } else if (op == "limits") {
        core::PerCcxOcLimitsRequest req;
        req.hasPpt = opts.hasValue("--ppt");
        req.pptW = static_cast<std::uint32_t>(pptVal);
        req.hasTdc = opts.hasValue("--tdc");
        req.tdcA = static_cast<std::uint32_t>(tdcVal);
        req.hasEdc = opts.hasValue("--edc");
        req.edcA = static_cast<std::uint32_t>(edcVal);
        req.hasThm = opts.hasValue("--thm-c");
        req.thmC = static_cast<std::uint32_t>(thmCVal);
        req.hasFmax = opts.hasValue("--fmax");
        req.fmaxMhz = static_cast<std::uint32_t>(fmaxLimVal);
        req.hasScalar = opts.hasValue("--scalar");
        req.scalar = static_cast<std::uint32_t>(scalarLimVal);
        st = core::applyPerCcxOcLimits(ctx, req, smu);
    } else if (op == "oc-enable3") {
        st = core::applyPerCcxOcEnable3(ctx, smu);
    } else if (op == "curve-opt") {
        st = core::applyPerCcxOcCurveOpt(ctx, opts.hasFlag("--per-core"),
                                         static_cast<int>(ccd), static_cast<int>(coreIdx),
                                         static_cast<int>(sValue), smu);
    } else if (op == "fmax") {
        st = core::applyPerCcxOcFmax(ctx, static_cast<std::uint32_t>(offsetMhz), smu);
    } else if (op == "dynamic-mem") {
        st = core::toggleCpuFunctionsDynamicMem(dynState, smu);
    } else if (op == "one-core") {
        st = core::applyOneCoreValid(static_cast<int>(ccd), static_cast<int>(ccx),
                                     static_cast<int>(coreIdx), static_cast<int>(freqMhz),
                                     opts.hasFlag("--set-vid"), static_cast<int>(vidMv), smu);
    } else if (op == "mailbox") {
        st = core::applySmnMailbox(static_cast<int>(subpanel), static_cast<int>(comboIdx),
                                   cmdHex, argVal, opts.hasFlag("--flag"),
                                   static_cast<int>(ccd), static_cast<int>(ccx),
                                   static_cast<int>(coreIdx), smu, mode);
    } else if (op == "hotkey") {
        st = core::triggerAmdHotkey(hotkeyId, static_cast<int>(freqMhz), smu, mode);
    } else if (op == "perfbias") {
        st = core::applyPerfBiasPreset(ctx, pbPreset, *bundle.lowLevel, smu, mode);
    } else if (op == "skew") {
        st = core::applyQuadrantSkewRatios(quads, static_cast<unsigned>(ccxCount), smu);
    } else if (op == "ccx-profile") {
        st = core::applyCcxProfile(ccxProf, smu, mode);
    } else if (op == "bclk-write") {
        st = core::applyFchBclk(static_cast<int>(backendMode), targetMhz, currentMhz,
                                *bundle.lowLevel, bundle.ec.get(), bundle.ecSmbus.get(),
                                mode, ctx.logicalCpus);
    } else if (op == "pstate") {
        core::AmdPStateConfig cfg;
        cfg.pstateIndex = static_cast<unsigned>(pstateIdx);
        cfg.enable = !opts.hasFlag("--disable");
        cfg.fid = static_cast<std::uint16_t>(fidVal);
        cfg.did = static_cast<std::uint8_t>(didVal);
        cfg.vid = static_cast<std::uint16_t>(vidVal);
        cfg.cpbEnable = !opts.hasFlag("--cpb-disable");
        cfg.targetFreqMhz = opts.hasValue("--freq-mhz") ? static_cast<std::uint32_t>(freqMhz) : 0u;
        cfg.targetVidMv = opts.hasValue("--vid-mv") ? static_cast<std::uint32_t>(vidMv) : 0u;
        cfg.iddValue = opts.hasValue("--idd") ? static_cast<int>(iddVal) : -1;
        st = core::applyAmdPState(ctx, cfg, *bundle.lowLevel);
    } else if (op == "smuio") {
        st = core::applySmuioField(opts.getString("--value"),
                                   static_cast<unsigned>(busNum),
                                   static_cast<unsigned>(devNum),
                                   static_cast<unsigned>(fnNum),
                                   static_cast<std::uint16_t>(regVal),
                                   static_cast<unsigned>(bitPos),
                                   static_cast<unsigned>(bitWidth),
                                   *bundle.lowLevel);
    } else if (op == "dram-mv") {
        // On AMD hosts route through AM5 i2c-dev -> ensureAmdFchSmb (never Intel 0xefa0).
        const std::uint8_t probeAddr = (railKind == 1) ? 0x28u : 0x22u;
        core::R8SmbusI2cTransport *dramSmb = nullptr;
        std::string smbErr;
        const int brc = resolveCpuFuncPrimarySmbus(
            ctx, bundle, probeAddr, dramSmb, dramResolvedBus, smbErr);
        if (brc != 0 || !dramSmb) {
            const int err = (brc != 0) ? brc : -ENODEV;
            return r9EmitEnvelope(out, kCmdName, 3, err,
                                  smbErr.empty() ? "Motherboard SMBus transport unavailable" : smbErr, {
                                      {"subcommand", quote("cpufunctions")},
                                      {"op", quote(op)},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        st = core::applyLegacyAsusDramMv(static_cast<int>(railKind),
                                         static_cast<std::uint32_t>(dramMv),
                                         *dramSmb);
    }

    Fields data = {
        {"subcommand", quote("cpufunctions")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"mode", quote(s03ModeName(mode))},
        {"dialog_title", quote(st.dialogTitle)},
        {"dialog_body", quote(st.dialogBody)},
        {"applied_actions", stringVectorJson(st.appliedActions)},
        {"legacy_quirk_witnessed", boolean(st.legacyQuirkWitnessed)},
        {"legacy_quirk_id", quote(st.legacyQuirkId)},
        {"dynamic_mem_state", boolean(dynState)},
        {"x3d_flush_count", number(static_cast<double>(smu.flushCount()))},
        {"smu_trace", smuTraceJson(smu.trace())}
    };
    if (!dramResolvedBus.empty()) {
        data.push_back({"resolved_bus", quote(dramResolvedBus)});
    }
    if (st.error != 0) {
        const std::string msg = !st.dialogBody.empty() ? st.dialogBody : r9ErrnoMessage(st.error);
        return r9EmitEnvelope(out, kCmdName, 3, st.error, msg, data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ===========================================================================
// 4. percore-cppc (Read without --apply; Write requires --apply)
// ===========================================================================
int runPercoreCppc(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--apply", "--zen5"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--cpu", "--mode", "--freq-mhz",
        "--max-perf", "--nom-perf", "--des-perf", "--epp", "--msr-p0", "--edits"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("percore-cppc")}
        });
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {
                                  {"subcommand", quote("percore-cppc")}
                              });
    }

    core::R84S03Mode mode = core::R84S03Mode::SafeHardwareWrite;
    if (!parseS03Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("percore-cppc")}
        });
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") &&
            !parseKeyValueEdits(opts.getString("--edits"), edits, parseErr)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("percore-cppc")}
            });
        }
        return emitCaptureBoardPanel(out, "percore-cppc", opts.getString("--capture"),
                                     edits.empty() ? nullptr : &edits);
    }

    const bool hasMaxPerf = opts.hasValue("--max-perf") || opts.hasValue("--freq-mhz");
    const bool hasNomPerf = opts.hasValue("--nom-perf");
    const bool hasDesPerf = opts.hasValue("--des-perf");
    const bool hasEpp = opts.hasValue("--epp");
    const bool hasWriteParam = hasMaxPerf || hasNomPerf || hasDesPerf || hasEpp;
    const std::string defaultOp = opts.hasValue("--msr-p0") ? "decode-p0"
                                : (hasWriteParam ? "write" : "read");
    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", defaultOp)));

    if (op == "decode-p0") {
        std::uint64_t msrP0 = 0;
        if (!opts.getHex64("--msr-p0", msrP0, parseErr, ~static_cast<std::uint64_t>(0), true, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("percore-cppc")},
                {"op", quote(op)}
            });
        }
        const bool isZen5 = opts.hasFlag("--zen5");
        std::uint32_t mhz = 0;
        bool dfs9Bug = false;
        const int rc = core::decodePState0FreqMhz(msrP0, mode, mhz, &dfs9Bug, isZen5);
        if (rc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rc,
                                  isZen5 ? "Invalid PState0 MSR (fid12==0)"
                                         : "Invalid PState0 MSR (dfs==0)", {
                {"subcommand", quote("percore-cppc")},
                {"op", quote(op)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("percore-cppc")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(s03ModeName(mode))},
            {"is_zen5", boolean(isZen5)},
            {"msr_p0", quote(r9HexString(msrP0, 8u))},
            {"p0_freq_mhz", number(static_cast<double>(mhz))},
            {"dfs_eq_9_bug_witnessed", boolean(dfs9Bug)}
        });
    }

    if (op != "read" && op != "write") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unknown percore-cppc --op (read|write|decode-p0): " + op, {
                                  {"subcommand", quote("percore-cppc")}
                              });
    }

    std::uint64_t cpu = 0, freqMhz = 0, maxPerf = 0, nomPerf = 0, desPerf = 0, epp = 0;
    if (!opts.getUInt64("--cpu", cpu, parseErr, 65535u, false, 0u) ||
        !opts.getUInt64("--freq-mhz", freqMhz, parseErr, 15000u, false, 0u) ||
        !opts.getUInt64("--max-perf", maxPerf, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--nom-perf", nomPerf, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--des-perf", desPerf, parseErr, 255u, false, 0u) ||
        !opts.getUInt64("--epp", epp, parseErr, 255u, false, 0u)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("percore-cppc")},
            {"op", quote(op)}
        });
    }

    if (op == "write") {
        std::string applyErr;
        if (r9RequireApplyFlag(opts, "r9-amd-oc percore-cppc write", applyErr) != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, applyErr, {
                {"subcommand", quote("percore-cppc")},
                {"op", quote(op)},
                {"hardware_accessed", boolean(false)}
            });
        }
        if (!hasMaxPerf && !hasNomPerf && !hasDesPerf && !hasEpp) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "percore-cppc write requires at least one of --freq-mhz, --max-perf, --nom-perf, --des-perf, --epp", {
                                      {"subcommand", quote("percore-cppc")},
                                      {"op", quote(op)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        if (opts.hasValue("--freq-mhz") && freqMhz == 0u && !opts.hasValue("--max-perf")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "percore-cppc --freq-mhz must be > 0 (use --max-perf 0 to write raw maxPerf=0)", {
                                      {"subcommand", quote("percore-cppc")},
                                      {"op", quote(op)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int hrc = hw.acquire(bundle, &hwErr);
    if (hrc != 0 || !bundle.hasLowLevel()) {
        const int err = (hrc != 0) ? hrc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, err,
                              hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                  {"subcommand", quote("percore-cppc")},
                                  {"op", quote(op)},
                                  {"offline", boolean(false)},
                                  {"hardware_accessed", boolean(false)}
                              });
    }
    const int amdRc = checkAmdLiveHostOrEmit(bundle, out, "percore-cppc", op);
    if (amdRc != 0) return amdRc;

    core::PercoreCppcState st;
    if (op == "write") {
        core::PercoreCppcState req;
        req.freqMhz = static_cast<std::uint32_t>(freqMhz);
        req.maxPerf = static_cast<std::uint8_t>(maxPerf);
        req.nomPerf = static_cast<std::uint8_t>(nomPerf);
        req.desPerf = static_cast<std::uint8_t>(desPerf);
        req.epp = static_cast<std::uint8_t>(epp);
        req.hasMaxPerf = hasMaxPerf;
        req.hasNomPerf = hasNomPerf;
        req.hasDesPerf = hasDesPerf;
        req.hasEpp = hasEpp;
        const int wrc = core::writePercoreCppc(static_cast<unsigned>(cpu), req, *bundle.lowLevel, mode);
        if (wrc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, wrc, r9ErrnoMessage(wrc), {
                {"subcommand", quote("percore-cppc")},
                {"op", quote(op)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"cpu", number(static_cast<double>(cpu))}
            });
        }
    }

    const int rrc = core::readPercoreCppc(static_cast<unsigned>(cpu), *bundle.lowLevel, mode, st);
    const bool allowZeroNomReadback =
        (op == "write" && rrc == -EINVAL && st.nomPerf == 0u && st.p0FreqMhz >= 25u);
    if (rrc != 0 && !allowZeroNomReadback) {
        return r9EmitEnvelope(out, kCmdName, 3, rrc, r9ErrnoMessage(rrc), {
            {"subcommand", quote("percore-cppc")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"cpu", number(static_cast<double>(cpu))}
        });
    }

    return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
        {"subcommand", quote("percore-cppc")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"mode", quote(s03ModeName(mode))},
        {"cpu", number(static_cast<double>(cpu))},
        {"write_applied", boolean(op == "write")},
        {"p0_freq_mhz", number(static_cast<double>(st.p0FreqMhz))},
        {"freq_mhz", number(static_cast<double>(st.freqMhz))},
        {"max_perf", number(static_cast<double>(st.maxPerf))},
        {"nom_perf", number(static_cast<double>(st.nomPerf))},
        {"des_perf", number(static_cast<double>(st.desPerf))},
        {"epp", number(static_cast<double>(st.epp))},
        {"dfs_eq_9_bug_witnessed", boolean(st.dfsEq9BugWitnessed)}
    });
}

// ===========================================================================
// 5. clkstretch (Read-Only)
// ===========================================================================
const char *clkStretchStateName(core::ClkStretchDetector::State s) {
    switch (s) {
    case core::ClkStretchDetector::State::Idle: return "idle";
    case core::ClkStretchDetector::State::Sampling: return "sampling";
    case core::ClkStretchDetector::State::Complete: return "complete";
    case core::ClkStretchDetector::State::Stopped: return "stopped";
    }
    return "unknown";
}

int runClkStretch(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {
        "--capture", "--samples", "--interval-ms", "--mode", "--restarts", "--cpu"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("clkstretch")}
        });
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {
                                  {"subcommand", quote("clkstretch")}
                              });
    }

    core::R84S03Mode mode = core::R84S03Mode::SafeHardwareWrite;
    if (!parseS03Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("clkstretch")}
        });
    }

    std::uint64_t restarts = 1u;
    std::uint64_t cpu = 0u;
    std::uint64_t intervalMs = 15u;
    if (!opts.getUInt64("--restarts", restarts, parseErr, 64u, false, 1u) ||
        restarts == 0u ||
        !opts.getUInt64("--cpu", cpu, parseErr, 65535u, false, 0u) ||
        !opts.getUInt64("--interval-ms", intervalMs, parseErr, 500u, false, 15u)) {
        if (parseErr.empty()) parseErr = "Invalid --restarts (1..64) or --interval-ms (0..500)";
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("clkstretch")}
        });
    }

    // Disambiguate `--samples`:
    // - Contains ',' or ';' -> offline CSV sample triples (c0,set_ghz,eff_ghz;...)
    // - Plain integer 1..100 -> live delta sampling count (default 20)
    bool hasOfflineSamples = false;
    std::uint64_t liveSampleCount = 20u;
    if (!opts.hasValue("--capture") && opts.hasValue("--samples")) {
        const std::string samplesArg = trimAscii(opts.getString("--samples"));
        if (samplesArg.find(',') != std::string::npos ||
            samplesArg.find(';') != std::string::npos) {
            hasOfflineSamples = true;
        } else {
            if (!R9CliOptions::parseUInt64(samplesArg, liveSampleCount, 100u) ||
                liveSampleCount == 0u) {
                return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                      "Invalid --samples (expected live count 1..100 or offline c0,set_ghz,eff_ghz;... triples)", {
                                          {"subcommand", quote("clkstretch")}
                                      });
            }
        }
    }

    std::vector<core::ClkStretchSample> samples;
    bool offline = false;
    bool hwAccessed = false;

    if (opts.hasValue("--capture")) {
        offline = true;
        std::string text;
        std::string readErr;
        const int rrc = r9ReadCaptureFileText(opts.getString("--capture"), text, readErr);
        if (rrc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rrc, readErr, {
                {"subcommand", quote("clkstretch")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
        try {
            core::capture_json::Parser parser(text, kR9MaxCaptureFileBytes, 32768u);
            const core::capture_json::Json root = parser.parse();
            core::capture_json::check(root.kind == core::capture_json::Json::Object,
                                      "Expected JSON object in clkstretch capture");
            const core::capture_json::Json &src = root.has("inputs") ? root.at("inputs") : root;
            if (src.has("mode") && !opts.hasValue("--mode")) {
                if (src.at("mode").text == "replay") mode = core::R84S03Mode::FaithfulElfReplay;
                else if (src.at("mode").text == "safe") mode = core::R84S03Mode::SafeHardwareWrite;
            }
            const core::capture_json::Json &arr = src.at("samples");
            core::capture_json::check(arr.kind == core::capture_json::Json::Array,
                                      "Expected samples array");
            for (std::size_t i = 0; i < arr.items.size(); ++i) {
                const core::capture_json::Json &item = arr.items[i];
                core::capture_json::check(item.kind == core::capture_json::Json::Object,
                                          "Expected sample object");
                double c0 = 0.0, setG = 0.0, effG = 0.0;
                core::capture_json::check(R9CliOptions::parseDouble(item.at("c0").text, c0), "Invalid c0");
                core::capture_json::check(R9CliOptions::parseDouble(item.at("set").text, setG), "Invalid set");
                core::capture_json::check(R9CliOptions::parseDouble(item.at("eff").text, effG), "Invalid eff");
                samples.push_back(core::ClkStretchSample(
                    static_cast<float>(c0), static_cast<float>(setG), static_cast<float>(effG)));
            }
        } catch (const std::exception &ex) {
            return r9EmitEnvelope(out, kCmdName, 3, -EINVAL, ex.what(), {
                {"subcommand", quote("clkstretch")},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else if (hasOfflineSamples) {
        offline = true;
        const std::vector<std::string> entries = splitChar(opts.getString("--samples"), ';');
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const std::string item = trimAscii(entries[i]);
            if (item.empty()) continue;
            const std::vector<std::string> cols = splitChar(item, ',');
            if (cols.size() != 3u) {
                return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                      "Each sample in --samples must be c0,set_ghz,eff_ghz", {
                                          {"subcommand", quote("clkstretch")}
                                      });
            }
            double c0 = 0.0, setG = 0.0, effG = 0.0;
            if (!R9CliOptions::parseDouble(cols[0], c0) ||
                !R9CliOptions::parseDouble(cols[1], setG) ||
                !R9CliOptions::parseDouble(cols[2], effG)) {
                return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                      "Invalid floating-point triple in --samples", {
                                          {"subcommand", quote("clkstretch")}
                                      });
            }
            samples.push_back(core::ClkStretchSample(
                static_cast<float>(c0), static_cast<float>(setG), static_cast<float>(effG)));
        }
    } else {
        // Live read-only delta APERF/MPERF sampling over `liveSampleCount` windows
        // spaced by `intervalMs`: MSR 0xC0010293 (set freq), MSR 0xC0010064 (P0 nominal MPERF ref),
        // and consecutive delta MSR 0x000000E8/0x000000E7 (APERF/MPERF).
        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int hrc = hw.acquire(bundle, &hwErr);
        if (hrc != 0 || !bundle.hasLowLevel()) {
            const int err = (hrc != 0) ? hrc : -ENODEV;
            return r9EmitEnvelope(out, kCmdName, 3, err,
                                  hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                      {"subcommand", quote("clkstretch")},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        const int amdRc = checkAmdLiveHostOrEmit(bundle, out, "clkstretch", std::string());
        if (amdRc != 0) return amdRc;
        hwAccessed = true;
        const unsigned ucpu = static_cast<unsigned>(cpu);
        const bool isZen5 = core::isAmdZen5Bus(*bundle.lowLevel, ucpu);

        // Optional P0 reference frequency (MPERF increments at P0 nominal clock on AMD).
        bool hasP0 = false;
        std::uint32_t p0Mhz = 0u;
        std::uint64_t msrP0 = 0u;
        if (bundle.lowLevel->msrRead(ucpu, 0xc0010064u, msrP0) == 0 &&
            core::decodePState0FreqMhz(msrP0, mode, p0Mhz, nullptr, isZen5) == 0 &&
            p0Mhz > 0u) {
            hasP0 = true;
        }

        // Initial baseline read (also validates MSR 0xC0010293 before delaying).
        std::uint64_t msr293 = 0u;
        const int rc293Init = bundle.lowLevel->msrRead(ucpu, 0xc0010293u, msr293);
        if (rc293Init != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rc293Init, r9ErrnoMessage(rc293Init), {
                {"subcommand", quote("clkstretch")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
        core::AmdVfCoreSample vfInit;
        const int drcInit = core::decodeAmdMsrC0010293(msr293, vfInit, isZen5);
        if (drcInit != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, drcInit,
                                  isZen5 ? "Invalid MSR 0xC0010293 (fid12==0)"
                                         : "Invalid MSR 0xC0010293 (did==0)", {
                {"subcommand", quote("clkstretch")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }

        std::uint64_t prevMperf = 0u, prevAperf = 0u;
        int prevRcm = bundle.lowLevel->msrRead(ucpu, 0x000000e7u, prevMperf);
        int prevRca = bundle.lowLevel->msrRead(ucpu, 0x000000e8u, prevAperf);

        samples.reserve(static_cast<std::size_t>(liveSampleCount));
        for (std::uint64_t s = 0u; s < liveSampleCount; ++s) {
            if (intervalMs > 0u) {
                const int dlyRc = bundle.lowLevel->clock().delayUs(
                    static_cast<std::uint32_t>(intervalMs * 1000u));
                if (dlyRc != 0) {
                    return r9EmitEnvelope(out, kCmdName, 3, dlyRc, r9ErrnoMessage(dlyRc), {
                        {"subcommand", quote("clkstretch")},
                        {"offline", boolean(false)},
                        {"hardware_accessed", boolean(true)}
                    });
                }
            }
            const int rc293 = bundle.lowLevel->msrRead(ucpu, 0xc0010293u, msr293);
            if (rc293 != 0) {
                return r9EmitEnvelope(out, kCmdName, 3, rc293, r9ErrnoMessage(rc293), {
                    {"subcommand", quote("clkstretch")},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(true)}
                });
            }
            core::AmdVfCoreSample vf;
            const int drc = core::decodeAmdMsrC0010293(msr293, vf, isZen5);
            if (drc != 0) {
                return r9EmitEnvelope(out, kCmdName, 3, drc,
                                      isZen5 ? "Invalid MSR 0xC0010293 (fid12==0)"
                                             : "Invalid MSR 0xC0010293 (did==0)", {
                    {"subcommand", quote("clkstretch")},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(true)}
                });
            }
            std::uint64_t curMperf = 0u, curAperf = 0u;
            const int rcm = bundle.lowLevel->msrRead(ucpu, 0x000000e7u, curMperf);
            const int rca = bundle.lowLevel->msrRead(ucpu, 0x000000e8u, curAperf);

            const float setGhz = static_cast<float>(vf.freqMhz) / 1000.0f;
            float effGhz = setGhz;
            float c0Pct = 0.0f;
            if (prevRcm == 0 && prevRca == 0 && rcm == 0 && rca == 0) {
                const std::uint64_t dMperf = curMperf - prevMperf;
                const std::uint64_t dAperf = curAperf - prevAperf;
                if (dMperf > 0u) {
                    c0Pct = 100.0f;
                    const double refGhz = hasP0
                        ? (static_cast<double>(p0Mhz) / 1000.0)
                        : static_cast<double>(setGhz);
                    const double ratio = static_cast<double>(dAperf) / static_cast<double>(dMperf);
                    if (std::isfinite(ratio) && ratio > 0.0 && ratio <= 3.0) {
                        effGhz = static_cast<float>(refGhz * ratio);
                    }
                }
            }
            prevMperf = curMperf;
            prevAperf = curAperf;
            prevRcm = rcm;
            prevRca = rca;
            samples.push_back(core::ClkStretchSample(c0Pct, setGhz, effGhz));
        }
    }

    core::ClkStretchDetector det(mode);
    for (std::uint64_t r = 0; r < restarts; ++r) {
        det.start();
    }
    bool complete = false;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        complete = det.ingest(samples[i]);
    }
    const double lastSetMhz = samples.empty() ? 0.0 : static_cast<double>(samples.back().setGhz) * 1000.0;
    const double lastEffMhz = samples.empty() ? 0.0 : static_cast<double>(samples.back().effGhz) * 1000.0;

    return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
        {"subcommand", quote("clkstretch")},
        {"offline", boolean(offline)},
        {"hardware_accessed", boolean(hwAccessed)},
        {"mode", quote(s03ModeName(mode))},
        {"state", quote(clkStretchStateName(det.state()))},
        {"interval_ms", number(static_cast<double>(offline ? 0u : intervalMs))},
        {"samples_ingested", number(static_cast<double>(samples.size()))},
        {"sample_count", number(static_cast<double>(det.sampleCount()))},
        {"target_samples", number(static_cast<double>(core::ClkStretchDetector::kTargetSamples))},
        {"complete", boolean(complete)},
        {"stretch_detected", boolean(det.stretchDetected())},
        {"last_set_mhz", number(lastSetMhz)},
        {"last_eff_mhz", number(lastEffMhz)},
        {"average_stretch_mhz", number(det.averageStretchMhz())},
        {"active_timer_count", number(static_cast<double>(det.activeTimerCount()))},
        {"leaked_timer_count", number(static_cast<double>(det.leakedTimerCount()))}
    });
}

// ===========================================================================
// 6. slip (parse/serialize/capture offline; live step requires --apply)
// ===========================================================================
int runSlip(const std::vector<std::string> &args,
            std::ostream &out,
            const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--manual-voltage", "--include-temp-line", "--oc-active"
    };
    const std::vector<std::string> keys = {
        "--capture", "--op", "--profile-file", "--ccx-mhz", "--voltage-mv",
        "--load-threshold", "--temp-threshold", "--cpu-load", "--temp-c",
        "--mode", "--edits"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("slip")}
        });
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {
                                  {"subcommand", quote("slip")}
                              });
    }

    core::R84S03Mode mode = core::R84S03Mode::SafeHardwareWrite;
    if (!parseS03Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("slip")}
        });
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") &&
            !parseKeyValueEdits(opts.getString("--edits"), edits, parseErr)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("slip")}
            });
        }
        return emitCaptureBoardPanel(out, "slip", opts.getString("--capture"),
                                     edits.empty() ? nullptr : &edits);
    }

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "step")));
    if (op != "step" && op != "parse" && op != "serialize") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unknown slip --op (step|parse|serialize): " + op, {
                                  {"subcommand", quote("slip")}
                              });
    }

    if (op == "step") {
        std::string applyErr;
        if (r9RequireApplyFlag(opts, "r9-amd-oc slip step", applyErr) != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, applyErr, {
                {"subcommand", quote("slip")},
                {"op", quote(op)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    core::SlipProfile prof;
    if (opts.hasValue("--profile-file")) {
        std::string fileText;
        std::string readErr;
        const int rrc = r9ReadCaptureFileText(opts.getString("--profile-file"), fileText, readErr);
        if (rrc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rrc, readErr, {
                {"subcommand", quote("slip")},
                {"op", quote(op)},
                {"offline", boolean(op != "step")},
                {"hardware_accessed", boolean(false)}
            });
        }
        std::vector<std::string> lines;
        std::istringstream iss(fileText);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
        const int prc = core::parseSlipProfileLines(lines, mode, prof);
        if (prc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, prc, "Invalid slip .sav profile file", {
                {"subcommand", quote("slip")},
                {"op", quote(op)},
                {"offline", boolean(op != "step")},
                {"hardware_accessed", boolean(false)}
            });
        }
    } else {
        if (opts.hasValue("--ccx-mhz")) {
            std::vector<int> vals;
            if (!parseIntCsv(opts.getString("--ccx-mhz"), vals, 0, 10000, parseErr) || vals.size() > 16u) {
                if (parseErr.empty()) parseErr = "--ccx-mhz accepts at most 16 entries";
                return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                    {"subcommand", quote("slip")},
                    {"op", quote(op)}
                });
            }
            for (std::size_t i = 0; i < vals.size(); ++i) prof.ccxMhz[i] = vals[i];
        }
        std::int64_t vm = 0, lt = 0, tt = 0;
        const std::int64_t maxSlipMv = (mode == core::R84S03Mode::SafeHardwareWrite) ? 1560 : 2500;
        if (!opts.getInt64("--voltage-mv", vm, parseErr, 0, maxSlipMv, false, 0) ||
            (mode == core::R84S03Mode::SafeHardwareWrite && vm > 0 && vm < 800) ||
            !opts.getInt64("--load-threshold", lt, parseErr, 0, 100, false, 50) ||
            !opts.getInt64("--temp-threshold", tt, parseErr, 0, 130, false, 85)) {
            if (parseErr.empty()) parseErr = "--voltage-mv must be 0 or within [800, 1560] mV in safe mode";
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("slip")},
                {"op", quote(op)}
            });
        }
        prof.voltageMv = static_cast<int>(vm);
        prof.loadThresholdPct = static_cast<int>(lt);
        prof.tempThresholdC = static_cast<int>(tt);
        prof.manualVoltageMode = opts.hasFlag("--manual-voltage");
    }

    if (op == "parse" || op == "serialize") {
        const std::vector<std::string> lines =
            core::serializeSlipProfileLines(prof, opts.hasFlag("--include-temp-line"));
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("slip")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(s03ModeName(mode))},
            {"ccx_mhz", intArray16Json(prof.ccxMhz)},
            {"voltage_mv", number(static_cast<double>(prof.voltageMv))},
            {"load_threshold_pct", number(static_cast<double>(prof.loadThresholdPct))},
            {"temp_threshold_c", number(static_cast<double>(prof.tempThresholdC))},
            {"manual_voltage_mode", boolean(prof.manualVoltageMode)},
            {"legacy_18_line_bug_witnessed", boolean(prof.legacy18LineBugWitnessed)},
            {"serialized_lines", stringVectorJson(lines)}
        });
    }

    double cpuLoad = 0.0, tempC = 50.0;
    if (!opts.getDouble("--cpu-load", cpuLoad, parseErr, 0.0, 100.0, true, 0.0) ||
        !opts.getDouble("--temp-c", tempC, parseErr, -50.0, 150.0, false, 50.0)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("slip")},
            {"op", quote(op)}
        });
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int hrc = hw.acquire(bundle, &hwErr);
    if (hrc != 0 || !bundle.hasLowLevel()) {
        const int err = (hrc != 0) ? hrc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, err,
                              hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                  {"subcommand", quote("slip")},
                                  {"op", quote(op)},
                                  {"offline", boolean(false)},
                                  {"hardware_accessed", boolean(false)}
                              });
    }
    const int amdRc = checkAmdLiveHostOrEmit(bundle, out, "slip", op);
    if (amdRc != 0) return amdRc;

    core::R8AmdPlatformContext ctx;
    (void)core::detectAmdPlatformContext(*bundle.lowLevel, ctx);
    core::R8LiveAmdSmuTransport smu(*bundle.lowLevel, ctx, mode);

    bool ocActive = opts.hasFlag("--oc-active");
    bool stubHit = false;
    const int rc = core::stepSlipGovernor(prof, static_cast<float>(cpuLoad),
                                          static_cast<float>(tempC), smu, mode,
                                          ocActive, &stubHit);
    const Fields data = {
        {"subcommand", quote("slip")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"mode", quote(s03ModeName(mode))},
        {"oc_active", boolean(ocActive)},
        {"linux_stub_triggered", boolean(stubHit)},
        {"manual_voltage_mode", boolean(prof.manualVoltageMode)},
        {"legacy_18_line_bug_witnessed", boolean(prof.legacy18LineBugWitnessed)},
        {"cpu_load_pct", number(cpuLoad)},
        {"temp_c", number(tempC)},
        {"smu_trace", smuTraceJson(smu.trace())}
    };
    if (rc != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, rc, r9ErrnoMessage(rc), data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ===========================================================================
// 7. bycore (parse/serialize/capture offline; live step requires --apply)
// ===========================================================================
std::string byCoreRowsJson(const std::vector<core::ByCoreRuleRow> &rows) {
    std::vector<std::string> items;
    items.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        std::vector<std::string> ccx;
        ccx.reserve(4u);
        for (std::size_t c = 0; c < 4u; ++c) ccx.push_back(number(static_cast<double>(rows[i].ccxMhz[c])));
        items.push_back(object({
            {"threshold", number(static_cast<double>(rows[i].threshold))},
            {"ccx_mhz", array(ccx)},
            {"oc_vid_mv", number(static_cast<double>(rows[i].ocVidMv))}
        }));
    }
    return array(items);
}

int runByCore(const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--core-csv", "--power-csv", "--temp-csv",
        "--core-csv-file", "--core-c0", "--power-w", "--core-temp",
        "--core-count", "--ccx-count", "--edits"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("bycore")}
        });
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {
                                  {"subcommand", quote("bycore")}
                              });
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") &&
            !parseKeyValueEdits(opts.getString("--edits"), edits, parseErr)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("bycore")}
            });
        }
        return emitCaptureBoardPanel(out, "bycore", opts.getString("--capture"),
                                     edits.empty() ? nullptr : &edits);
    }

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "step")));
    if (op != "step" && op != "parse" && op != "serialize") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unknown bycore --op (step|parse|serialize): " + op, {
                                  {"subcommand", quote("bycore")}
                              });
    }

    if (op == "step") {
        std::string applyErr;
        if (r9RequireApplyFlag(opts, "r9-amd-oc bycore step", applyErr) != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, applyErr, {
                {"subcommand", quote("bycore")},
                {"op", quote(op)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    std::string coreCsvText = opts.getString("--core-csv");
    if (opts.hasValue("--core-csv-file")) {
        std::string readErr;
        const int rrc = r9ReadCaptureFileText(opts.getString("--core-csv-file"), coreCsvText, readErr);
        if (rrc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rrc, readErr, {
                {"subcommand", quote("bycore")},
                {"op", quote(op)},
                {"offline", boolean(op != "step")},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    auto normalizeRowsCsv = [](const std::string &raw) -> std::string {
        std::string s = raw;
        for (std::size_t i = 0; i < s.size(); ++i) {
            if (s[i] == ';') s[i] = '\n';
        }
        return s;
    };

    std::vector<core::ByCoreRuleRow> coreRules, powerRules, tempRules;
    if (!coreCsvText.empty()) {
        if (core::parseByCoreCsv(normalizeRowsCsv(coreCsvText), coreRules) != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Invalid --core-csv (expected 6 integer cols per row)", {
                {"subcommand", quote("bycore")},
                {"op", quote(op)}
            });
        }
    }
    if (opts.hasValue("--power-csv")) {
        if (core::parseByCoreCsv(normalizeRowsCsv(opts.getString("--power-csv")), powerRules) != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Invalid --power-csv", {
                {"subcommand", quote("bycore")},
                {"op", quote(op)}
            });
        }
    }
    if (opts.hasValue("--temp-csv")) {
        if (core::parseByCoreCsv(normalizeRowsCsv(opts.getString("--temp-csv")), tempRules) != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Invalid --temp-csv", {
                {"subcommand", quote("bycore")},
                {"op", quote(op)}
            });
        }
    }

    if (op == "parse" || op == "serialize") {
        if (coreRules.empty() && powerRules.empty() && tempRules.empty()) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Provide at least one of --core-csv, --core-csv-file, --power-csv, --temp-csv", {
                                      {"subcommand", quote("bycore")},
                                      {"op", quote(op)}
                                  });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("bycore")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"core_rules", byCoreRowsJson(coreRules)},
            {"power_rules", byCoreRowsJson(powerRules)},
            {"temp_rules", byCoreRowsJson(tempRules)},
            {"serialized_core_csv", quote(core::serializeByCoreCsv(coreRules))}
        });
    }

    core::ByCoreTelemetry tele;
    std::uint64_t coreCount = 8u;
    std::uint64_t ccxCountOpt = 0u;
    double powerW = 0.0;
    if (!opts.getUInt64("--core-count", coreCount, parseErr, 16u, false, 8u) ||
        coreCount == 0u ||
        (opts.hasValue("--ccx-count") &&
         (!opts.getUInt64("--ccx-count", ccxCountOpt, parseErr, 4u, true, 0u) || ccxCountOpt == 0u)) ||
        !opts.getDouble("--power-w", powerW, parseErr, 0.0, 2000.0, false, 0.0)) {
        if (parseErr.empty()) parseErr = "Invalid --core-count (1..16) or --ccx-count (1..4)";
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("bycore")},
            {"op", quote(op)}
        });
    }
    tele.coreCount = static_cast<unsigned>(coreCount);
    tele.packagePowerW = static_cast<float>(powerW);

    if (opts.hasValue("--core-c0")) {
        if (!parseFloatCsv(opts.getString("--core-c0"), tele.coreC0Pct, parseErr)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("bycore")},
                {"op", quote(op)}
            });
        }
    }
    if (opts.hasValue("--core-temp")) {
        std::vector<float> temps;
        if (!parseFloatCsv(opts.getString("--core-temp"), temps, parseErr) || temps.size() > 16u) {
            if (parseErr.empty()) parseErr = "--core-temp accepts at most 16 entries";
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("bycore")},
                {"op", quote(op)}
            });
        }
        for (std::size_t i = 0; i < temps.size(); ++i) tele.coreTempC[i] = temps[i];
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int hrc = hw.acquire(bundle, &hwErr);
    if (hrc != 0 || !bundle.hasLowLevel()) {
        const int err = (hrc != 0) ? hrc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, err,
                              hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                  {"subcommand", quote("bycore")},
                                  {"op", quote(op)},
                                  {"offline", boolean(false)},
                                  {"hardware_accessed", boolean(false)}
                              });
    }
    const int amdRc = checkAmdLiveHostOrEmit(bundle, out, "bycore", op);
    if (amdRc != 0) return amdRc;

    core::R8AmdPlatformContext ctx;
    (void)core::detectAmdPlatformContext(*bundle.lowLevel, ctx);
#ifdef __linux__
    unsigned osLogical = 0u;
    unsigned osPhysical = 0u;
    if (readLinuxCpuTopology("/sys/devices/system/cpu", osLogical, osPhysical) &&
        osLogical > 0u) {
        ctx.logicalCpus = osLogical;
        ctx.physicalCores = (osPhysical > 0u) ? osPhysical : osLogical;
        if (ctx.isAmd) {
            const bool eightCoreCcx = ctx.isGranite || ctx.isRaphael || ctx.isShimada ||
                                      ctx.isStrixHalo || ctx.isGpt || ctx.isPhoenix ||
                                      ctx.familyType >= 0x19u;
            ctx.ccxCount = eightCoreCcx
                ? std::max(1u, (ctx.physicalCores + 7u) / 8u)
                : std::max(1u, (ctx.physicalCores + 3u) / 4u);
        } else {
            ctx.ccxCount = 0u;
        }
    }
#endif
    if (!opts.hasValue("--core-count") && ctx.physicalCores > 0u) {
        tele.coreCount = std::min<unsigned>(16u, ctx.physicalCores);
    }
    if (opts.hasValue("--ccx-count")) {
        tele.ccxCount = static_cast<unsigned>(ccxCountOpt);
    } else if (ctx.ccxCount > 0u) {
        tele.ccxCount = std::min<unsigned>(4u, ctx.ccxCount);
    }

    core::R8LiveAmdSmuTransport smu(*bundle.lowLevel, ctx, core::R84S03Mode::SafeHardwareWrite);

    std::string logOut;
    const int rc = core::evaluateByCoreStep(coreRules, powerRules, tempRules, tele, smu, logOut);
    const Fields data = {
        {"subcommand", quote("bycore")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"core_count", number(static_cast<double>(tele.coreCount))},
        {"ccx_count", number(static_cast<double>(tele.ccxCount))},
        {"core_rule_count", number(static_cast<double>(coreRules.size()))},
        {"power_rule_count", number(static_cast<double>(powerRules.size()))},
        {"temp_rule_count", number(static_cast<double>(tempRules.size()))},
        {"telemetry_log", quote(logOut)},
        {"smu_trace", smuTraceJson(smu.trace())}
    };
    if (rc != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, rc, r9ErrnoMessage(rc), data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ===========================================================================
// 8. xfr-sim (eval/capture offline; temp-guard/close live require --apply)
// ===========================================================================
int runXfrSim(const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--gt8-cores", "--oc-enabled",
        "--loop-connected", "--loop2-connected"
    };
    const std::vector<std::string> keys = {
        "--capture", "--op", "--model", "--features", "--temp-c", "--mode", "--edits"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("xfr-sim")}
        });
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {
                                  {"subcommand", quote("xfr-sim")}
                              });
    }

    core::R84S03Mode mode = core::R84S03Mode::SafeHardwareWrite;
    if (!parseS03Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("xfr-sim")}
        });
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") &&
            !parseKeyValueEdits(opts.getString("--edits"), edits, parseErr)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("xfr-sim")}
            });
        }
        return emitCaptureBoardPanel(out, "xfr-sim", opts.getString("--capture"),
                                     edits.empty() ? nullptr : &edits);
    }

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "eval")));
    if (op != "eval" && op != "temp-guard" && op != "close") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unknown xfr-sim --op (eval|temp-guard|close): " + op, {
                                  {"subcommand", quote("xfr-sim")}
                              });
    }

    if (op == "eval") {
        const std::string model = toLowerAscii(trimAscii(opts.getString("--model", "vid")));
        if (model != "vid" && model != "freqc" && model != "voltc" &&
            model != "freq2" && model != "all") {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Unknown xfr-sim --model (vid|freqc|voltc|freq2|all): " + model, {
                                      {"subcommand", quote("xfr-sim")},
                                      {"op", quote(op)}
                                  });
        }
        std::vector<double> features;
        if (opts.hasValue("--features") &&
            !parseDoubleCsv(opts.getString("--features"), features, parseErr)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("xfr-sim")},
                {"op", quote(op)}
            });
        }
        bool u1 = true, u2 = true, u3 = true, u4 = true;
        const bool gt8 = opts.hasFlag("--gt8-cores");
        const double vidV = core::evaluateXfrVidModel(features, gt8, u1);
        const double freqc = core::evaluateXfrFreqcModel(features, u2);
        const double voltc = core::evaluateXfrVoltcModel(features, u3);
        const double freq2 = core::evaluateXfrFreq2Model(features, u4);
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("xfr-sim")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"model", quote(model)},
            {"gt8_cores", boolean(gt8)},
            {"empirical_model_unverified", boolean(u1 && u2 && u3 && u4)},
            {"vid_v", number(vidV)},
            {"freqc", number(freqc)},
            {"voltc", number(voltc)},
            {"freq2", number(freq2)}
        });
    }

    // Write operations: temp-guard / close require --apply before acquiring hardware
    std::string applyErr;
    if (r9RequireApplyFlag(opts, "r9-amd-oc xfr-sim " + op, applyErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, applyErr, {
            {"subcommand", quote("xfr-sim")},
            {"op", quote(op)},
            {"hardware_accessed", boolean(false)}
        });
    }

    double tempC = 75.0;
    if (op == "temp-guard" &&
        !opts.getDouble("--temp-c", tempC, parseErr, -50.0, 150.0, true, 75.0)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("xfr-sim")},
            {"op", quote(op)}
        });
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int hrc = hw.acquire(bundle, &hwErr);
    if (hrc != 0 || !bundle.hasLowLevel()) {
        const int err = (hrc != 0) ? hrc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, err,
                              hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                  {"subcommand", quote("xfr-sim")},
                                  {"op", quote(op)},
                                  {"offline", boolean(false)},
                                  {"hardware_accessed", boolean(false)}
                              });
    }
    const int amdRc = checkAmdLiveHostOrEmit(bundle, out, "xfr-sim", op);
    if (amdRc != 0) return amdRc;

    core::R8AmdPlatformContext ctx;
    (void)core::detectAmdPlatformContext(*bundle.lowLevel, ctx);
    core::R8LiveAmdSmuTransport smu(*bundle.lowLevel, ctx, mode);

    core::XfrSimState st;
    st.ocEnabled = opts.hasFlag("--oc-enabled");
    st.xfrLoopConnected = opts.hasFlag("--loop-connected");
    st.xfrLoop2Connected = opts.hasFlag("--loop2-connected");

    int rc = 0;
    if (op == "temp-guard") {
        rc = core::stepXfrTempGuard(static_cast<float>(tempC), st, smu);
    } else {
        core::closeXfrSim(st, mode, &smu);
    }

    const Fields data = {
        {"subcommand", quote("xfr-sim")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"mode", quote(s03ModeName(mode))},
        {"temp_c", number(tempC)},
        {"oc_enabled", boolean(st.ocEnabled)},
        {"thermal_tripped", boolean(st.thermalTripped)},
        {"xfr_loop_connected", boolean(st.xfrLoopConnected)},
        {"xfr_loop2_connected", boolean(st.xfrLoop2Connected)},
        {"legacy_loop2_leak_witnessed", boolean(st.legacyLoop2LeakWitnessed)},
        {"smu_trace", smuTraceJson(smu.trace())}
    };
    if (rc != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, rc, r9ErrnoMessage(rc), data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ===========================================================================
// 9. amdvf (read-only decode/score/dispatch/live-msr; sweep requires --apply)
// ===========================================================================
int runAmdVf(const std::vector<std::string> &args,
             std::ostream &out,
             const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--raphael", "--granite", "--tr5", "--zen5"
    };
    const std::vector<std::string> keys = {
        "--capture", "--op", "--msr", "--cpu", "--button", "--brand",
        "--elapsed-sec", "--features", "--model", "--scale-a", "--scale-b",
        "--scale-x", "--worker-kind", "--core-c0", "--core-set", "--core-eff",
        "--target-core", "--scalar", "--bclk-mhz", "--worker-count", "--mode",
        "--freq-mhz", "--vid-mv", "--edits"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("amdvf")}
        });
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {
                                  {"subcommand", quote("amdvf")}
                              });
    }

    core::R84S03Mode mode = core::R84S03Mode::SafeHardwareWrite;
    if (!parseS03Mode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("amdvf")}
        });
    }

    if (opts.hasValue("--capture")) {
        std::map<std::string, std::string> edits;
        if (opts.hasValue("--edits") &&
            !parseKeyValueEdits(opts.getString("--edits"), edits, parseErr)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("amdvf")}
            });
        }
        return emitCaptureBoardPanel(out, "amdvf", opts.getString("--capture"),
                                     edits.empty() ? nullptr : &edits);
    }

    const std::string defaultOp = opts.hasValue("--msr") ? "decode-msr"
                                : (opts.hasValue("--button") ? "dispatch" : "live-msr");
    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", defaultOp)));

    if (op == "decode-msr") {
        std::uint64_t rawMsr = 0;
        if (!opts.getHex64("--msr", rawMsr, parseErr, ~static_cast<std::uint64_t>(0), true, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)}
            });
        }
        const bool isZen5 = opts.hasFlag("--zen5") || opts.hasFlag("--granite");
        core::AmdVfCoreSample sample;
        const int rc = core::decodeAmdMsrC0010293(rawMsr, sample, isZen5);
        if (rc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rc,
                                  isZen5 ? "Invalid MSR 0xC0010293 (fid12==0)"
                                         : "Invalid MSR 0xC0010293 (did==0)", {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)},
                {"offline", boolean(true)},
                {"hardware_accessed", boolean(false)},
                {"empirical_model_unverified", boolean(true)}
            });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("amdvf")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"is_zen5", boolean(isZen5)},
            {"msr", quote(r9HexString(rawMsr, 8u))},
            {"freq_mhz", number(static_cast<double>(sample.freqMhz))},
            {"vid_mv", number(static_cast<double>(sample.vidMv))},
            {"empirical_model_unverified", boolean(sample.empirical_model_unverified)}
        });
    }

    if (op == "dispatch") {
        core::AmdVfButton btn = core::AmdVfButton::GetMaxFreq;
        const std::string btnText = opts.getString("--button", "get-max-freq");
        if (!parseAmdVfButtonName(btnText, btn)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Unknown amdvf --button: " + btnText, {
                                      {"subcommand", quote("amdvf")},
                                      {"op", quote(op)}
                                  });
        }
        core::R8AmdPlatformContext ctx;
        ctx.isRaphael = opts.hasFlag("--raphael");
        ctx.isGranite = opts.hasFlag("--granite");
        ctx.isTr5 = opts.hasFlag("--tr5");
        ctx.cpuBrand = opts.getString("--brand");
        const core::AmdVfButtonDispatch disp = core::resolveAmdVfButtonDispatch(ctx, btn);
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("amdvf")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"button", quote(btnText)},
            {"label", quote(disp.label)},
            {"is_granite", boolean(ctx.isGranite)},
            {"uses_raphael_path", boolean(disp.usesRaphaelPath)},
            {"uses_tr5_path", boolean(disp.usesTr5Path)},
            {"requires_live_threads", boolean(disp.requiresLiveThreads)},
            {"helper_name", quote(disp.helperName)},
            {"known_raphael_sku", boolean(core::isKnownRaphaelBrandSku(ctx.cpuBrand))},
            {"known_granite_sku", boolean(core::isKnownGraniteBrandSku(ctx.cpuBrand))}
        });
    }

    if (op == "score") {
        double elapsed = 0.0;
        if (!opts.getDouble("--elapsed-sec", elapsed, parseErr, 0.0, 100000.0, true, 0.0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)}
            });
        }
        std::int64_t a = 0, b = 0, x = 0;
        if (!opts.getInt64("--scale-a", a, parseErr, -1000000000000LL, 1000000000000LL, false, 0) ||
            !opts.getInt64("--scale-b", b, parseErr, -1000000000000LL, 1000000000000LL, false, 0) ||
            !opts.getInt64("--scale-x", x, parseErr, -1000000000000LL, 1000000000000LL, false, 0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)}
            });
        }
        const double score = core::computeAllRoundPerfStepScore(elapsed);
        const std::int64_t scaled = core::scaleitFixedPoint(a, b, x);
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("amdvf")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"elapsed_sec", number(elapsed)},
            {"perf_score", number(score)},
            {"scaleit_result", number(static_cast<double>(scaled))},
            {"empirical_model_unverified", boolean(true)}
        });
    }

    if (op == "model") {
        const std::string model = toLowerAscii(trimAscii(opts.getString("--model", "freq2c")));
        std::vector<double> features;
        if (opts.hasValue("--features") &&
            !parseDoubleCsv(opts.getString("--features"), features, parseErr)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)}
            });
        }
        bool empiricalUnverified = true;
        double val = 0.0;
        if (model == "current-thresh") val = core::computeAmdVfCurrentThresh(features, empiricalUnverified);
        else if (model == "freq2c") val = core::computeAmdVfFreq2c(features, empiricalUnverified);
        else if (model == "voltc") val = core::computeAmdVfVoltc(features, empiricalUnverified);
        else if (model == "sil-quality") val = core::computeAmdVfSilQuality(features, empiricalUnverified);
        else if (model == "scaling") val = core::computeAmdVfScaling(features, empiricalUnverified);
        else {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Unknown amdvf --model (current-thresh|freq2c|voltc|sil-quality|scaling): " + model, {
                                      {"subcommand", quote("amdvf")},
                                      {"op", quote(op)}
                                  });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("amdvf")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"model", quote(model)},
            {"value", number(val)},
            {"empirical_model_unverified", boolean(empiricalUnverified)}
        });
    }

    if (op == "reader-step") {
        core::AmdVfWorkerKind kind = core::AmdVfWorkerKind::ReaderThread;
        const std::string kindText = opts.getString("--worker-kind", "reader");
        if (!parseAmdVfWorkerKindName(kindText, kind)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Unknown --worker-kind: " + kindText, {
                                      {"subcommand", quote("amdvf")},
                                      {"op", quote(op)}
                                  });
        }
        std::vector<float> c0, setG, effG;
        std::uint64_t targetCore = 0u;
        double scalar = 0.0, bclk = 100.0;
        if (!parseFloatCsv(opts.getString("--core-c0"), c0, parseErr) ||
            !parseFloatCsv(opts.getString("--core-set"), setG, parseErr) ||
            !parseFloatCsv(opts.getString("--core-eff"), effG, parseErr) ||
            !opts.getUInt64("--target-core", targetCore, parseErr, 255u, false, 0u) ||
            !opts.getDouble("--scalar", scalar, parseErr, -1e6, 1e6, false, 0.0) ||
            !opts.getDouble("--bclk-mhz", bclk, parseErr, -1000.0, 1000.0, false, 100.0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)}
            });
        }
        const core::AmdVfReaderStepResult res = core::stepAmdVfReaderWorker(
            kind, c0, setG, effG, static_cast<unsigned>(targetCore),
            static_cast<float>(scalar), bclk);
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("amdvf")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"worker_kind", quote(kindText)},
            {"sample_accepted", boolean(res.sampleAccepted)},
            {"tuple", floatVectorJson(res.tuple)},
            {"active_cores", uintVectorJson(res.activeCores)},
            {"max_freq_mhz", number(res.maxFreqMhz)},
            {"clamped_bclk_mhz", number(res.clampedBclkMhz)}
        });
    }

    if (op == "worker-shutdown") {
        std::uint64_t workerCount = 4u;
        if (!opts.getUInt64("--worker-count", workerCount, parseErr, 64u, false, 4u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)}
            });
        }
        core::AmdVfWorkerPool pool;
        pool.threadsLeft.store(static_cast<int>(workerCount));
        for (std::uint64_t i = 0; i < workerCount; ++i) {
            core::AmdVfWorkerRecord rec;
            rec.kind = core::AmdVfWorkerKind::WorkingThread;
            rec.running = true;
            pool.workers.push_back(rec);
        }
        int remaining = static_cast<int>(workerCount);
        if (workerCount > 0u) remaining = core::completeAmdVfWorkingThread(pool);
        core::shutdownAmdVfWorkers(pool, mode);
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("amdvf")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(s03ModeName(mode))},
            {"threads_left_after_one_complete", number(static_cast<double>(remaining))},
            {"primer_stop_requested", boolean(pool.primerStopRequested)},
            {"deleted_worker_count", number(static_cast<double>(pool.deletedWorkerCount))},
            {"leaked_worker_count", number(static_cast<double>(pool.leakedWorkerCount))},
            {"self_delete_later_count", number(static_cast<double>(pool.selfDeleteLaterCount))}
        });
    }

    if (op == "export-csv") {
        std::vector<std::vector<std::string>> allCore;
        if (opts.hasValue("--features")) {
            allCore.push_back(splitChar(opts.getString("--features"), ','));
        }
        const core::AmdVfCsvExportResult exp = core::exportAmdVfCsvBundle(
            allCore, std::vector<std::vector<std::string>>(),
            std::vector<std::vector<std::string>>());
        const Fields data = {
            {"subcommand", quote("amdvf")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"dialog_title", quote(exp.dialogTitle)},
            {"dialog_body", quote(exp.dialogBody)},
            {"written_filenames", stringVectorJson(exp.writtenFilenames)},
            {"written_payloads", stringVectorJson(exp.writtenPayloads)}
        };
        if (exp.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, exp.error, exp.dialogBody, data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "live-msr") {
        std::uint64_t cpu = 0u;
        if (!opts.getUInt64("--cpu", cpu, parseErr, 65535u, false, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)}
            });
        }
        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int hrc = hw.acquire(bundle, &hwErr);
        if (hrc != 0 || !bundle.hasLowLevel()) {
            const int err = (hrc != 0) ? hrc : -ENODEV;
            return r9EmitEnvelope(out, kCmdName, 3, err,
                                  hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                      {"subcommand", quote("amdvf")},
                                      {"op", quote(op)},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        const int amdRc = checkAmdLiveHostOrEmit(bundle, out, "amdvf", op);
        if (amdRc != 0) return amdRc;
        std::uint64_t rawMsr = 0;
        const int rrc = bundle.lowLevel->msrRead(static_cast<unsigned>(cpu), 0xc0010293u, rawMsr);
        if (rrc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rrc, r9ErrnoMessage(rrc), {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)}
            });
        }
        const bool isZen5 = opts.hasFlag("--zen5") || opts.hasFlag("--granite") ||
                            core::isAmdZen5Bus(*bundle.lowLevel, static_cast<unsigned>(cpu));
        core::AmdVfCoreSample sample;
        const int drc = core::decodeAmdMsrC0010293(rawMsr, sample, isZen5);
        if (drc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, drc,
                                  isZen5 ? "Invalid MSR 0xC0010293 (fid12==0)"
                                         : "Invalid MSR 0xC0010293 (did==0)", {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"empirical_model_unverified", boolean(true)}
            });
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("amdvf")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"cpu", number(static_cast<double>(cpu))},
            {"is_zen5", boolean(isZen5)},
            {"msr", quote(r9HexString(rawMsr, 8u))},
            {"freq_mhz", number(static_cast<double>(sample.freqMhz))},
            {"vid_mv", number(static_cast<double>(sample.vidMv))},
            {"empirical_model_unverified", boolean(sample.empirical_model_unverified)}
        });
    }

    if (op == "sweep") {
        std::string applyErr;
        if (r9RequireApplyFlag(opts, "r9-amd-oc amdvf sweep", applyErr) != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, applyErr, {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)},
                {"hardware_accessed", boolean(false)}
            });
        }
        std::int64_t freqMhz = 0, vidMv = 0;
        std::uint64_t cpu = 0;
        const std::int64_t maxSweepVidMv = (mode == core::R84S03Mode::SafeHardwareWrite) ? 1560 : 2400;
        if (!opts.getUInt64("--cpu", cpu, parseErr, 65535u, false, 0u) ||
            !opts.getInt64("--freq-mhz", freqMhz, parseErr, 1000, 10000, true, 0) ||
            !opts.getInt64("--vid-mv", vidMv, parseErr, 700, maxSweepVidMv, true, 0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("amdvf")},
                {"op", quote(op)}
            });
        }
        R9CliLazyHardware hw(factory);
        core::R9LiveTransportBundle bundle;
        std::string hwErr;
        const int hrc = hw.acquire(bundle, &hwErr);
        if (hrc != 0 || !bundle.hasLowLevel()) {
            const int err = (hrc != 0) ? hrc : -ENODEV;
            return r9EmitEnvelope(out, kCmdName, 3, err,
                                  hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                      {"subcommand", quote("amdvf")},
                                      {"op", quote(op)},
                                      {"offline", boolean(false)},
                                      {"hardware_accessed", boolean(false)}
                                  });
        }
        const int amdRc = checkAmdLiveHostOrEmit(bundle, out, "amdvf", op);
        if (amdRc != 0) return amdRc;
        core::R8AmdPlatformContext ctx;
        (void)core::detectAmdPlatformContext(*bundle.lowLevel, ctx);
        core::R8LiveAmdSmuTransport smu(*bundle.lowLevel, ctx, mode);
        // D06-R10-07: Safe DVFS ordering — raise VID BEFORE enabling OC & setting all-core frequency!
        int rc = smu.setOcVidMv(static_cast<int>(vidMv));
        if (rc == 0) rc = smu.setOcMode(true);
        if (rc == 0) rc = smu.setAllCoreFreqMhz(static_cast<int>(freqMhz));
        std::uint64_t rawMsr = 0;
        core::AmdVfCoreSample sample;
        const bool isZen5 = opts.hasFlag("--zen5") || opts.hasFlag("--granite") ||
                            core::isAmdZen5Bus(*bundle.lowLevel, static_cast<unsigned>(cpu));
        if (rc == 0) {
            rc = bundle.lowLevel->msrRead(static_cast<unsigned>(cpu), 0xc0010293u, rawMsr);
            if (rc == 0) rc = core::decodeAmdMsrC0010293(rawMsr, sample, isZen5);
        }
        const Fields data = {
            {"subcommand", quote("amdvf")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"cpu", number(static_cast<double>(cpu))},
            {"requested_freq_mhz", number(static_cast<double>(freqMhz))},
            {"requested_vid_mv", number(static_cast<double>(vidMv))},
            {"readback_freq_mhz", number(static_cast<double>(sample.freqMhz))},
            {"readback_vid_mv", number(static_cast<double>(sample.vidMv))},
            {"empirical_model_unverified", boolean(true)},
            {"smu_trace", smuTraceJson(smu.trace())}
        };
        if (rc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rc, r9ErrnoMessage(rc), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                          "Unknown amdvf --op: " + op, {
                              {"subcommand", quote("amdvf")}
                          });
}

// ===========================================================================
// 10. granite-audit (Strictly Read-Only; ALWAYS same_boot_verified=false &
//     mp5_commit_verified=false)
// ===========================================================================
Fields graniteHonestyBaseFields(bool offline) {
    return {
        {"subcommand", quote("granite-audit")},
        {"offline", boolean(offline)},
        {"hardware_accessed", boolean(false)},
        {"same_boot_verified", boolean(false)},
        {"mp5_commit_verified", boolean(false)},
        {"physical_core_binding_verified", boolean(false)},
        {"physical_unit_verified", boolean(false)},
        {"runtime_write_enabled", boolean(false)},
        {"has_620105_in_elf", boolean(false)},
        {"has_620205_in_elf", boolean(false)},
        {"new_elf_granite_labels_added", boolean(false)}
    };
}

int runGraniteAudit(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    (void)factory; // Strictly read-only offline audit: never opens live hardware.
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {"--json", "--boundaries-only", "--full-words"};
    const std::vector<std::string> keys = {"--capture", "--raw-hex", "--version", "--bclk-mhz"};
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, graniteHonestyBaseFields(true));
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              graniteHonestyBaseFields(true));
    }

    core::AmdPmOptions pmOpts;
    if (opts.hasValue("--bclk-mhz")) {
        double bclk = 0.0;
        if (!opts.getDouble("--bclk-mhz", bclk, parseErr, 0.0, 1000.0, true, 0.0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, graniteHonestyBaseFields(true));
        }
        pmOpts.hasBclk = true;
        pmOpts.bclkMHz = bclk;
    }

    std::uint64_t versionArg = 0u;
    const bool hasVersionArg = opts.hasValue("--version");
    if (hasVersionArg &&
        !opts.getHex64("--version", versionArg, parseErr, 0xffffffffu, true, 0u)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, graniteHonestyBaseFields(true));
    }

    if (opts.hasFlag("--boundaries-only") ||
        (!opts.hasValue("--capture") && !opts.hasValue("--raw-hex"))) {
        const std::vector<core::GraniteOpenBoundaryRecord> &bounds =
            core::r8GraniteXUnknownBoundaries();
        Fields data = graniteHonestyBaseFields(true);
        data.push_back({"boundary_count", number(static_cast<double>(bounds.size()))});
        data.push_back({"open_boundaries", graniteBoundariesJson(bounds)});
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    std::vector<std::uint8_t> tableBytes;
    std::uint32_t tableVersion = static_cast<std::uint32_t>(versionArg);

    if (opts.hasValue("--raw-hex")) {
        if (!hasVersionArg) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Missing required option --version with --raw-hex (0x620105 or 0x620205)",
                                  graniteHonestyBaseFields(true));
        }
        std::string hexErr;
        if (!decodeHexString(opts.getString("--raw-hex"), tableBytes, hexErr)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, hexErr, graniteHonestyBaseFields(true));
        }
    } else {
        // --capture FILE (supports raw binary .bin/.pm OR JSON capture)
        std::vector<std::uint8_t> rawFile;
        std::string readErr;
        const int rrc = r9ReadCaptureFileBytes(opts.getString("--capture"), rawFile, readErr);
        if (rrc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rrc, readErr, graniteHonestyBaseFields(true));
        }
        std::size_t firstNonSpace = 0;
        while (firstNonSpace < rawFile.size() &&
               std::isspace(static_cast<unsigned char>(rawFile[firstNonSpace])) != 0) {
            ++firstNonSpace;
        }
        const bool looksJson = (firstNonSpace < rawFile.size() && rawFile[firstNonSpace] == '{');

        if (!looksJson) {
            tableBytes = std::move(rawFile);
            if (!hasVersionArg) {
                if (tableBytes.size() == 1828u) tableVersion = 0x00620105u;
                else if (tableBytes.size() == 2452u) tableVersion = 0x00620205u;
                else {
                    return r9EmitEnvelope(out, kCmdName, 3, -EMSGSIZE,
                                          "Raw binary Granite PM file must be 1828 B (0x620105) or 2452 B (0x620205)",
                                          graniteHonestyBaseFields(true));
                }
            }
        } else {
            const std::string text(reinterpret_cast<const char *>(rawFile.data()), rawFile.size());
            try {
                core::capture_json::Parser parser(text, kR9MaxCaptureFileBytes, 65536u);
                const core::capture_json::Json root = parser.parse();
                core::capture_json::check(root.kind == core::capture_json::Json::Object,
                                          "Expected JSON object in Granite capture");
                const core::capture_json::Json &src = root.has("inputs") ? root.at("inputs") : root;
                core::capture_json::check(src.kind == core::capture_json::Json::Object,
                                          "Expected JSON object in Granite capture inputs");

                // Strictly reject any capture attempting to falsify honesty invariants!
                const char *const kForbiddenTrue[] = {
                    "same_boot_verified",
                    "mp5_commit_verified",
                    "physical_core_binding_verified",
                    "physical_unit_verified",
                    "runtime_write_enabled"
                };
                for (std::size_t i = 0; i < sizeof(kForbiddenTrue) / sizeof(kForbiddenTrue[0]); ++i) {
                    const char *k = kForbiddenTrue[i];
                    if ((root.has(k) && root.at(k).kind == core::capture_json::Json::Boolean && root.at(k).text == "true") ||
                        (src.has(k) && src.at(k).kind == core::capture_json::Json::Boolean && src.at(k).text == "true")) {
                        return r9EmitEnvelope(out, kCmdName, 3, -EINVAL,
                                              std::string("Capture cannot assert ") + k + "=true",
                                              graniteHonestyBaseFields(true));
                    }
                }

                if (root.has("action") &&
                    root.at("action").kind == core::capture_json::Json::String &&
                    root.at("action").text == "r8-granite-x-unknown-boundary") {
                    const std::vector<core::GraniteOpenBoundaryRecord> &bounds =
                        core::r8GraniteXUnknownBoundaries();
                    Fields data = graniteHonestyBaseFields(true);
                    data.push_back({"boundary_count", number(static_cast<double>(bounds.size()))});
                    data.push_back({"open_boundaries", graniteBoundariesJson(bounds)});
                    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
                }

                if (src.has("raw_hex") && src.has("version")) {
                    const core::capture_json::Json &verNode = src.at("version");
                    if (!hasVersionArg) {
                        if (verNode.kind == core::capture_json::Json::String) {
                            std::uint64_t parsedV = 0;
                            core::capture_json::check(R9CliOptions::parseHex64(verNode.text, parsedV, 0xffffffffu),
                                                      "Invalid Granite PM version hex");
                            tableVersion = static_cast<std::uint32_t>(parsedV);
                        } else {
                            tableVersion = core::capture_json::uint(verNode, 0xffffffffu);
                        }
                    }
                    core::capture_json::check(src.at("raw_hex").kind == core::capture_json::Json::String,
                                              "Expected raw_hex string");
                    std::string hexErr;
                    core::capture_json::check(decodeHexString(src.at("raw_hex").text, tableBytes, hexErr),
                                              hexErr.c_str());
                } else {
                    const core::AmdPmSnapshot pm = core::parseAmdPmCapture(text);
                    if (pm.error != 0 && pm.error != -EDOM) {
                        return r9EmitEnvelope(out, kCmdName, 3, pm.error,
                                              pm.detail.empty() ? r9ErrnoMessage(pm.error) : pm.detail,
                                              graniteHonestyBaseFields(true));
                    }
                    tableBytes = pm.raw;
                    if (!hasVersionArg) tableVersion = pm.version;
                }
            } catch (const std::exception &ex) {
                return r9EmitEnvelope(out, kCmdName, 3, -EINVAL, ex.what(),
                                      graniteHonestyBaseFields(true));
            }
        }
    }

    const core::GranitePmRawAudit audit =
        core::classifyGranitePmRawAudit(tableBytes, tableVersion, pmOpts);
    const bool fatalErr = (audit.error != 0 && audit.error != -EDOM);

    Fields data = graniteHonestyBaseFields(true);
    data.push_back({"version", quote(r9HexString(audit.version, 4u))});
    data.push_back({"captured_bytes", number(static_cast<double>(audit.capturedBytes))});
    data.push_back({"expected_bytes", number(static_cast<double>(audit.expectedBytes))});
    data.push_back({"target_slots", number(static_cast<double>(audit.targetSlots))});
    data.push_back({"core_slots", number(static_cast<double>(audit.coreSlots))});
    data.push_back({"audit_error", number(static_cast<double>(audit.error))});
    data.push_back({"detail", quote(audit.detail)});
    data.push_back({"counts", object({
        {"common_words", number(static_cast<double>(audit.commonWordCount))},
        {"unit_anchored_common", number(static_cast<double>(audit.unitAnchoredCommonCount))},
        {"traced_uncalibrated_common", number(static_cast<double>(audit.tracedUncalibratedCommonCount))},
        {"r7_raw_common", number(static_cast<double>(audit.r7RawCommonCount))},
        {"known_raw_common", number(static_cast<double>(audit.knownRawCommonCount))},
        {"unlabelled_common", number(static_cast<double>(audit.unlabelledCommonCount))},
        {"array_rows", number(static_cast<double>(audit.arrayRowCount))},
        {"unit_anchored_array_rows", number(static_cast<double>(audit.unitAnchoredArrayRowCount))},
        {"traced_uncalibrated_array_rows", number(static_cast<double>(audit.tracedUncalibratedArrayRowCount))},
        {"non_finite_words", number(static_cast<double>(audit.nonFiniteWordCount))}
    })});
    data.push_back({"open_boundaries", graniteBoundariesJson(audit.openBoundaries)});
    if (!fatalErr && opts.hasFlag("--full-words")) {
        data.push_back({"audit", core::granitePmRawAuditJson(audit)});
    }

    if (fatalErr) {
        return r9EmitEnvelope(out, kCmdName, 3, audit.error,
                              audit.detail.empty() ? r9ErrnoMessage(audit.error) : audit.detail,
                              data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ===========================================================================
// 11. tr5-fallback (mbec-boundaries/loadline-lookup/probe-ecsmb RO;
//     first/second/bclk/mb2-first/mb2-second/rw-ecram require --apply)
// ===========================================================================
int runTr5Fallback(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    R9CliOptions opts;
    std::string parseErr;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--probe-6c", "--probe-d2", "--no-probe-88",
        "--no-probe-a0", "--vrm-tr5-ll", "--enable-checked"
    };
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode", "--edits", "--vcore0-ll", "--vcore1-ll",
        "--d1-5", "--d1-6", "--offset", "--value", "--bank", "--level",
        "--offset-mv", "--addr", "--fch-misc-base"
    };
    if (opts.parse(args, 2u, flags, keys, parseErr) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("tr5-fallback")}
        });
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(), {
                                  {"subcommand", quote("tr5-fallback")}
                              });
    }

    core::R8AmdExecMode mode = core::R8AmdExecMode::SafeHardwareWrite;
    if (!parseAmdExecMode(opts, mode, parseErr)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("tr5-fallback")}
        });
    }

    std::map<std::string, std::string> edits;
    if (opts.hasValue("--edits") &&
        !parseKeyValueEdits(opts.getString("--edits"), edits, parseErr)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("tr5-fallback")}
        });
    }

    if (opts.hasValue("--capture")) {
        return emitCaptureBoardPanel(out, "tr5-fallback", opts.getString("--capture"),
                                     edits.empty() ? nullptr : &edits);
    }

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "mbec-boundaries")));

    if (op == "mbec-boundaries") {
        const std::vector<core::R8Mbec1405BoundaryRecord> &bounds =
            core::r8Wrx90Mbec1405Boundaries();
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("tr5-fallback")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"new_elf_mbec_evidence_added", boolean(false)},
            {"external_1405_capsule_present", boolean(false)},
            {"boundary_count", number(static_cast<double>(bounds.size()))},
            {"boundaries", mbecBoundariesJson(bounds)}
        });
    }

    if (op == "loadline-lookup") {
        std::uint64_t lvl = 1u;
        double offsetMv = 0.0;
        if (!opts.getUInt64("--level", lvl, parseErr, 8u, false, 1u) || lvl == 0u ||
            !opts.getDouble("--offset-mv", offsetMv, parseErr, -10000.0, 10000.0, false, 0.0)) {
            if (parseErr.empty()) parseErr = "Invalid --level (1..8)";
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
                {"subcommand", quote("tr5-fallback")},
                {"op", quote(op)}
            });
        }
        const std::uint16_t w283 = core::r8Tr5LoadlineWordCswtch283(static_cast<unsigned>(lvl));
        const std::uint16_t w1928 = core::r8Tr5LoadlineWordVrm1928(static_cast<unsigned>(lvl));
        const std::uint16_t w1929 = core::r8Tr5LoadlineWordVrm1929(static_cast<unsigned>(lvl));
        const std::uint16_t auxOff = core::r8EncodeTr5AuxOffsetWord(offsetMv, mode);
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", {
            {"subcommand", quote("tr5-fallback")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(amdExecModeName(mode))},
            {"level", number(static_cast<double>(lvl))},
            {"cswtch283_word", quote(r9HexString(w283, 2u))},
            {"vrm1928_word", quote(r9HexString(w1928, 2u))},
            {"vrm1929_word", quote(r9HexString(w1929, 2u))},
            {"offset_mv", number(offsetMv)},
            {"aux_offset_word", quote(r9HexString(auxOff, 2u))}
        });
    }

    const bool isProbe = (op == "probe-ecsmb");
    const bool isWrite =
        (op == "first" || op == "second" || op == "bclk" ||
         op == "mb2-first" || op == "mb2-second" || op == "rw-ecram");
    if (!isProbe && !isWrite) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unknown tr5-fallback --op: " + op, {
                                  {"subcommand", quote("tr5-fallback")}
                              });
    }

    if (isWrite) {
        std::string applyErr;
        if (r9RequireApplyFlag(opts, "r9-amd-oc tr5-fallback " + op, applyErr) != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, applyErr, {
                {"subcommand", quote("tr5-fallback")},
                {"op", quote(op)},
                {"hardware_accessed", boolean(false)}
            });
        }
    }

    std::uint64_t addrVal = 0x88u;
    std::uint64_t fchBase = UINT64_C(0xfed80e00);
    if (isProbe && !opts.getHex64("--addr", addrVal, parseErr, 0xffu, true, 0x88u)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("tr5-fallback")},
            {"op", quote(op)}
        });
    }
    if (!opts.getHex64("--fch-misc-base", fchBase, parseErr,
                       ~static_cast<std::uint64_t>(0), false, UINT64_C(0xfed80e00))) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, parseErr, {
            {"subcommand", quote("tr5-fallback")},
            {"op", quote(op)}
        });
    }

    R9CliLazyHardware hw(factory);
    core::R9LiveTransportBundle bundle;
    std::string hwErr;
    const int hrc = hw.acquire(bundle, &hwErr);
    if (hrc != 0 || !bundle.hasLowLevel() || !bundle.ec) {
        const int err = (hrc != 0) ? hrc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, err,
                              hwErr.empty() ? r9ErrnoMessage(err) : hwErr, {
                                  {"subcommand", quote("tr5-fallback")},
                                  {"op", quote(op)},
                                  {"offline", boolean(false)},
                                  {"hardware_accessed", boolean(false)}
                              });
    }
    const int amdRc = checkAmdLiveHostOrEmit(bundle, out, "tr5-fallback", op);
    if (amdRc != 0) return amdRc;

    if (isProbe) {
        core::R8AmdEcSmbusClient smb(*bundle.ec, bundle.lowLevel->clock(), mode);
        bool present = false;
        std::uint8_t rawStatus = 0;
        const int rc = smb.probeDevice(static_cast<std::uint8_t>(addrVal), present, rawStatus);
        const Fields data = {
            {"subcommand", quote("tr5-fallback")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"mode", quote(amdExecModeName(mode))},
            {"addr", quote(r9HexString(addrVal, 1u))},
            {"present", boolean(present)},
            {"raw_status", quote(r9HexString(rawStatus, 1u))}
        };
        if (rc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rc, r9ErrnoMessage(rc), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "rw-ecram") {
        core::R8RwEcramController ctrl(*bundle.ec, mode);
        const core::R8RwEcramWriteResult res = ctrl.clickWrite(
            opts.getString("--offset"), opts.getString("--value"),
            opts.getString("--bank"), true);
        const Fields data = {
            {"subcommand", quote("tr5-fallback")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"mode", quote(amdExecModeName(mode))},
            {"ec_write_issued", boolean(res.ecWriteIssued)},
            {"wire_bank", quote(r9HexString(res.wireBank, 1u))},
            {"wire_offset", quote(r9HexString(res.wireOffset, 1u))},
            {"wire_value", quote(r9HexString(res.wireValue, 1u))},
            {"first_value_armed", boolean(res.stateAfter.firstValueArmed)},
            {"cached_bank", number(static_cast<double>(res.stateAfter.cachedBank))},
            {"modal_title", quote(res.modalTitle)},
            {"modal_text", quote(res.modalText)},
            {"detail", quote(res.detail)}
        };
        if (res.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, res.error, res.detail, data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "mb2-first" || op == "mb2-second") {
        core::R8Tr5Mb2Controller ctrl(*bundle.ec, bundle.lowLevel->clock(),
                                      opts.hasFlag("--probe-6c"), mode);
        if (op == "mb2-first") {
            core::R8Tr5Mb2FirstRequest req;
            req.edits = edits;
            req.enableChecked = opts.hasFlag("--enable-checked");
            const core::R8Tr5Mb2FirstResult res = ctrl.applyFirst(req);
            const Fields data = {
                {"subcommand", quote("tr5-fallback")},
                {"op", quote(op)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"mode", quote(amdExecModeName(mode))},
                {"applied_modal_shown", boolean(res.appliedModalShown)},
                {"refresh_called", boolean(res.refreshCalled)},
                {"push_button_7_bound_on_linux_r8", boolean(res.pushButton7BoundOnLinuxR8)},
                {"enable_5c_after", quote(r9HexString(res.enable5cAfter, 1u))},
                {"enable_5d_after", quote(r9HexString(res.enable5dAfter, 1u))},
                {"detail", quote(res.detail)},
                {"field_events", tr5FieldEventsJson(res.fieldEvents)}
            };
            if (res.error != 0) {
                return r9EmitEnvelope(out, kCmdName, 3, res.error, res.detail, data);
            }
            return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
        } else {
            const core::R8Tr5Mb2SecondResult res =
                ctrl.applySecond(opts.getString("--vcore0-ll"), opts.getString("--vcore1-ll"));
            const int err = (res.error != 0) ? res.error : res.resumeError;
            const Fields data = {
                {"subcommand", quote("tr5-fallback")},
                {"op", quote(op)},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"mode", quote(amdExecModeName(mode))},
                {"addr0", quote(r9HexString(res.addresses[0], 1u))},
                {"addr1", quote(r9HexString(res.addresses[1], 1u))},
                {"applied_modal_shown", boolean(res.appliedModalShown)},
                {"refresh_called", boolean(res.refreshCalled)},
                {"detail", quote(res.detail)},
                {"field_events", tr5FieldEventsJson(res.fieldEvents)}
            };
            if (err != 0) {
                return r9EmitEnvelope(out, kCmdName, 3, err, res.detail, data);
            }
            return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
        }
    }

    core::R8Tr5MbFallbackConfig cfg;
    cfg.probe6c = opts.hasFlag("--probe-6c");
    cfg.probeD2 = opts.hasFlag("--probe-d2");
    cfg.probe88 = !opts.hasFlag("--no-probe-88");
    cfg.probeA0 = !opts.hasFlag("--no-probe-a0");
    cfg.vrmParentTr5LlFlag = opts.hasFlag("--vrm-tr5-ll");
    cfg.fchMiscBase = fchBase;
    cfg.mode = mode;

    // Resolve FCH SMBus via core::ensureAmdFchSmb(bundle); NEVER touch Intel 0xefa0
    // (bundle.mbSmb) on live AMD hosts! Fall back to bundle.mbSmb only on non-AMD hosts.
    core::R8SmbusI2cTransport *fchSmb = nullptr;
    std::string resolvedFchBus;
    int fchErr = 0;
    if (bundle.amdFchSmb) {
        fchSmb = bundle.amdFchSmb.get();
        resolvedFchBus = "amd-fch-smb";
    } else if (core::ensureAmdFchSmb(bundle, &fchErr) && bundle.amdFchSmb) {
        fchSmb = bundle.amdFchSmb.get();
        resolvedFchBus = "amd-fch-smb";
    } else {
        std::uint32_t hostPciId = 0u;
        const bool isAmdHost =
            (bundle.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, hostPciId) == 0 &&
             (hostPciId & 0xffffu) == 0x1022u);
        if (!isAmdHost) {
            (void)core::ensureMbSmb(bundle);
            if (bundle.mbSmb) {
                fchSmb = bundle.mbSmb.get();
                resolvedFchBus = "mb-smb";
            }
        }
    }
    if (!fchSmb) {
        const int err = (fchErr != 0) ? fchErr : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, err,
                              "AMD FCH SMBus unavailable (refusing Intel 0xefa0 fallback on AMD host)", {
                                  {"subcommand", quote("tr5-fallback")},
                                  {"op", quote(op)},
                                  {"offline", boolean(false)},
                                  {"hardware_accessed", boolean(true)}
                              });
    }

    core::R8Tr5MbFallbackController ctrl(*bundle.ec, *fchSmb, *bundle.lowLevel, cfg);

    if (op == "first") {
        core::R8Tr5MbFirstRequest req;
        req.edits = edits;
        req.enableChecked = opts.hasFlag("--enable-checked");
        const core::R8Tr5MbFirstResult res = ctrl.applyFirst(req);
        const int err = (res.error != 0) ? res.error : res.resumeError;
        const Fields data = {
            {"subcommand", quote("tr5-fallback")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"mode", quote(amdExecModeName(mode))},
            {"resolved_fch_bus", quote(resolvedFchBus)},
            {"primary_addr", quote(r9HexString(res.primaryAddr, 1u))},
            {"secondary_addr", quote(r9HexString(res.secondaryAddr, 1u))},
            {"applied_modal_shown", boolean(res.appliedModalShown)},
            {"refresh_called", boolean(res.refreshCalled)},
            {"enable_5c_after", quote(r9HexString(res.enable5cAfter, 1u))},
            {"enable_5d_after", quote(r9HexString(res.enable5dAfter, 1u))},
            {"detail", quote(res.detail)},
            {"field_events", tr5FieldEventsJson(res.fieldEvents)}
        };
        if (err != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, err, res.detail, data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "second") {
        core::R8Tr5MbSecondRequest req;
        req.edits = edits;
        const core::R8Tr5MbSecondResult res = ctrl.applySecond(req);
        const int err = (res.error != 0) ? res.error : res.resumeError;
        const Fields data = {
            {"subcommand", quote("tr5-fallback")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"mode", quote(amdExecModeName(mode))},
            {"resolved_fch_bus", quote(resolvedFchBus)},
            {"v0_addr_used", quote(r9HexString(res.v0AddrUsed, 1u))},
            {"v1_addr_used", quote(r9HexString(res.v1AddrUsed, 1u))},
            {"applied_modal_shown", boolean(res.appliedModalShown)},
            {"refresh_called", boolean(res.refreshCalled)},
            {"legacy_lineedit_15_bug_triggered", boolean(res.legacyLineEdit15BugTriggered)},
            {"detail", quote(res.detail)},
            {"field_events", tr5FieldEventsJson(res.fieldEvents)}
        };
        if (err != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, err, res.detail, data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    // op == "bclk"
    // D06-R10-11: lock_tsc() (MSR 0xC0010015 bit 21) before TR5 BCLK writes
    const int lrc = core::lockAmdTscAllThreads(*bundle.lowLevel, 1u);
    if (lrc != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, lrc, r9ErrnoMessage(lrc), {
            {"subcommand", quote("tr5-fallback")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)}
        });
    }
    const core::R8Tr5MbBclkResult res =
        ctrl.applyBclk(opts.getString("--d1-5"), opts.getString("--d1-6"));
    const Fields data = {
        {"subcommand", quote("tr5-fallback")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"mode", quote(amdExecModeName(mode))},
        {"resolved_fch_bus", quote(resolvedFchBus)},
        {"used_external_clockgen", boolean(res.usedExternalClockGen)},
        {"applied_modal_shown", boolean(res.appliedModalShown)},
        {"refresh_called", boolean(res.refreshCalled)},
        {"fch_programmed", boolean(res.fchProgrammed)},
        {"fch_reg08_after", quote(r9HexString(res.fchReg08After, 4u))},
        {"fch_reg10_after", quote(r9HexString(res.fchReg10After, 4u))},
        {"fch_reg40_after", quote(r9HexString(res.fchReg40After, 4u))},
        {"fd1_written", boolean(res.fd1Written)},
        {"fd0_written", boolean(res.fd0Written)},
        {"scratch0_written", boolean(res.scratch0Written)},
        {"scratch1_written", boolean(res.scratch1Written)},
        {"scratch0_word", quote(r9HexString(res.scratch0Word, 4u))},
        {"scratch1_word", quote(r9HexString(res.scratch1Word, 4u))},
        {"strap_value", number(static_cast<double>(res.strapValue))},
        {"detail", quote(res.detail)}
    };
    if (res.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, res.error, res.detail, data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

} // namespace

bool isR9D06Command(const std::string &name) {
    return name == kCmdName;
}

int runR9D06Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    if (args.empty() || args[0] != kCmdName) {
        return r9EmitEnvelope(out, args.empty() ? std::string() : args[0],
                              2, -EINVAL, "Unknown D06 command", {});
    }
    if (args.size() < 2u) {
        return r9EmitEnvelope(
            out, kCmdName, 2, -EINVAL,
            "Missing subcommand for r9-amd-oc (expected: detect, strix-pm, cpufunctions, "
            "percore-cppc, clkstretch, slip, bycore, xfr-sim, amdvf, granite-audit, tr5-fallback)",
            {});
    }

    const std::string &sub = args[1];
    if (sub == "detect")        return runDetect(args, out, factory);
    if (sub == "strix-pm")      return runStrixPm(args, out, factory);
    if (sub == "cpufunctions")  return runCpuFunctions(args, out, factory);
    if (sub == "percore-cppc")  return runPercoreCppc(args, out, factory);
    if (sub == "clkstretch")    return runClkStretch(args, out, factory);
    if (sub == "slip")          return runSlip(args, out, factory);
    if (sub == "bycore")        return runByCore(args, out, factory);
    if (sub == "xfr-sim")       return runXfrSim(args, out, factory);
    if (sub == "amdvf")         return runAmdVf(args, out, factory);
    if (sub == "granite-audit") return runGraniteAudit(args, out, factory);
    if (sub == "tr5-fallback")  return runTr5Fallback(args, out, factory);

    return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                          "Unknown subcommand for r9-amd-oc: " + sub, {
                              {"subcommand", quote(sub)}
                          });
}

const char *r9D06HelpAppendix() {
    return "\nR9 Domain D06 (AMD OC Suite, Strix Halo PM, CPPC, ClkStretch, V/F & Granite/TR5):\n"
           "  r9-amd-oc detect [--capture FILE] [--action NAME] [--brand TEXT] [--mode safe|replay] [--json]\n"
           "  r9-amd-oc strix-pm [--capture FILE | --base HEX] [--cores N] [--layout-version HEX] [--mode safe|replay] [--json]\n"
           "  r9-amd-oc cpufunctions [--capture FILE | --op OP ...] [--apply] [--mode safe|replay] [--json]\n"
           "  r9-amd-oc percore-cppc [--capture FILE | --op read|write|decode-p0 ...] [--cpu N] [--zen5] [--apply] [--mode safe|replay] [--json]\n"
           "  r9-amd-oc clkstretch [--capture FILE | --samples N|C0,SET,EFF;... | --cpu N] [--interval-ms M] [--restarts N] [--mode safe|replay] [--json]\n"
           "  r9-amd-oc slip [--capture FILE | --op step|parse|serialize ...] [--apply] [--mode safe|replay] [--json]\n"
           "  r9-amd-oc bycore [--capture FILE | --op step|parse|serialize ...] [--core-count N] [--ccx-count N] [--apply] [--json]\n"
           "  r9-amd-oc xfr-sim [--capture FILE | --op eval|temp-guard|close ...] [--apply] [--mode safe|replay] [--json]\n"
           "  r9-amd-oc amdvf [--capture FILE | --op decode-msr|live-msr|dispatch|score|model|reader-step|worker-shutdown|export-csv|sweep ...] [--granite] [--zen5] [--apply] [--json]\n"
           "  r9-amd-oc granite-audit [--boundaries-only | --capture FILE | --raw-hex HEX --version HEX] [--full-words] [--json]\n"
           "  r9-amd-oc tr5-fallback [--capture FILE | --op mbec-boundaries|loadline-lookup|probe-ecsmb|first|second|bclk|mb2-first|mb2-second|rw-ecram ...] [--apply] [--mode safe|replay] [--json]\n";
}

} } // namespace octool::cli
