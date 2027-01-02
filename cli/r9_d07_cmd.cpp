// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d07_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/board_panel.h"
#include "core/r84_s04a_intel_ctl.h"
#include "core/r8_intel_gaps.h"
#include "core/r8_route_actions.h"
#include "core/r9_parity_catalog.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef __linux__
#include <unistd.h>
#endif

namespace octool { namespace cli {

namespace {

using namespace octool::core;
using namespace octool::core::r84_s04a;

constexpr const char *kCmdName = "r9-intel-ctl";

std::string trimAsciiCopy(const std::string &s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1u);
}

std::vector<std::string> splitCsvTokens(const std::string &text) {
    std::vector<std::string> out;
    std::size_t start = 0u;
    while (start <= text.size()) {
        std::size_t comma = text.find(',', start);
        if (comma == std::string::npos) comma = text.size();
        out.push_back(trimAsciiCopy(text.substr(start, comma - start)));
        if (comma == text.size()) break;
        start = comma + 1u;
    }
    return out;
}

bool parseCsvDoubles(const std::string &text,
                     std::vector<double> &out,
                     const std::string &optName,
                     std::string &errorOut) {
    out.clear();
    const std::vector<std::string> toks = splitCsvTokens(text);
    if (toks.empty()) {
        errorOut = "Empty list for " + optName;
        return false;
    }
    for (std::size_t i = 0; i < toks.size(); ++i) {
        double v = 0.0;
        if (!R9CliOptions::parseDouble(toks[i], v)) {
            errorOut = "Invalid floating-point item in " + optName + ": " + toks[i];
            return false;
        }
        out.push_back(v);
    }
    return true;
}

bool parseCsvInts(const std::string &text,
                  std::vector<int> &out,
                  int minVal,
                  int maxVal,
                  const std::string &optName,
                  std::string &errorOut) {
    out.clear();
    const std::vector<std::string> toks = splitCsvTokens(text);
    if (toks.empty()) {
        errorOut = "Empty list for " + optName;
        return false;
    }
    for (std::size_t i = 0; i < toks.size(); ++i) {
        std::int64_t v = 0;
        if (!R9CliOptions::parseInt64(toks[i], v, minVal, maxVal)) {
            errorOut = "Invalid integer item in " + optName + ": " + toks[i];
            return false;
        }
        out.push_back(static_cast<int>(v));
    }
    return true;
}

bool parseCsvUint8Fixed8(const std::string &text,
                         std::array<std::uint8_t, 8> &out,
                         std::uint8_t fillDefault,
                         const std::string &optName,
                         std::string &errorOut) {
    out.fill(fillDefault);
    const std::vector<std::string> toks = splitCsvTokens(text);
    if (toks.empty() || toks.size() > 8u) {
        errorOut = "Expected 1..8 values for " + optName;
        return false;
    }
    std::uint8_t last = fillDefault;
    for (std::size_t i = 0; i < toks.size(); ++i) {
        std::uint64_t v = 0;
        if (!R9CliOptions::parseUInt64(toks[i], v, 255u)) {
            errorOut = "Invalid byte value in " + optName + ": " + toks[i];
            return false;
        }
        last = static_cast<std::uint8_t>(v);
        out[i] = last;
    }
    for (std::size_t i = toks.size(); i < 8u; ++i) {
        out[i] = last;
    }
    return true;
}

std::vector<std::string> quoteStringVec(const std::vector<std::string> &items) {
    std::vector<std::string> out;
    out.reserve(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        out.push_back(quote(items[i]));
    }
    return out;
}

bool parseS04aModeOpt(const R9CliOptions &opts,
                      R84S04aMode &modeOut,
                      std::string &errorOut) {
    const std::string m = opts.getString("--mode", "safe");
    if (m == "safe") {
        modeOut = R84S04aMode::SafeHardwareWrite;
        return true;
    }
    if (m == "replay") {
        modeOut = R84S04aMode::FaithfulElfReplay;
        return true;
    }
    errorOut = "Invalid --mode (expected 'safe' or 'replay'): " + m;
    return false;
}

bool parseIntelExecModeOpt(const R9CliOptions &opts,
                           R8IntelExecutionMode &modeOut,
                           std::string &errorOut) {
    const std::string m = opts.getString("--mode", "safe");
    if (m == "safe") {
        modeOut = R8IntelExecutionMode::SafeHardwareWrite;
        return true;
    }
    if (m == "replay") {
        modeOut = R8IntelExecutionMode::FaithfulElfReplay;
        return true;
    }
    errorOut = "Invalid --mode (expected 'safe' or 'replay'): " + m;
    return false;
}

bool buildTopologyFromOpts(const R9CliOptions &opts,
                           R8CoreTopology &topo,
                           std::string &errorOut) {
    std::uint64_t physCores = 8u;
    std::uint64_t logCores = 0u;
    std::uint64_t pCores = 0u;
    std::uint64_t eCores = 0u;
    std::uint64_t ccds = 0u;
    std::int64_t sp = 120;

    if (!opts.getUInt64("--cores", physCores, errorOut, 256u, false, 8u)) return false;
    if (physCores == 0u) {
        errorOut = "--cores must be >= 1";
        return false;
    }
    if (!opts.getUInt64("--logical-cores", logCores, errorOut, 512u, false, physCores)) return false;
    if (logCores == 0u) {
        errorOut = "--logical-cores must be >= 1";
        return false;
    }
    const std::uint64_t defaultPCores = (physCores >= 2u) ? (physCores / 2u) : physCores;
    if (!opts.getUInt64("--p-cores", pCores, errorOut, physCores, false, defaultPCores)) return false;
    if (!opts.getUInt64("--e-cores", eCores, errorOut, physCores, false, physCores - pCores)) return false;
    if (pCores + eCores > physCores) {
        errorOut = "--p-cores + --e-cores cannot exceed --cores";
        return false;
    }
    const std::uint64_t defaultCcds = (physCores >= 2u) ? 2u : 1u;
    if (!opts.getUInt64("--ccds", ccds, errorOut, 4u, false, defaultCcds)) return false;
    if (ccds == 0u) {
        errorOut = "--ccds must be >= 1";
        return false;
    }
    if (!opts.getInt64("--sp", sp, errorOut, 0, 300, false, 120)) return false;

    topo = R8CoreTopology();
    topo.physicalCores = static_cast<unsigned>(physCores);
    topo.logicalCores = static_cast<unsigned>(logCores);
    topo.pCoreCount = static_cast<unsigned>(pCores);
    topo.eCoreCount = static_cast<unsigned>(eCores);
    topo.ccdCount = static_cast<unsigned>(ccds);
    topo.overallSp = static_cast<int>(sp);

    topo.coreTypes.resize(topo.physicalCores, 1u);
    topo.physIds.resize(topo.physicalCores, 0u);
    topo.ccdOfCore.resize(topo.physicalCores, 0u);
    topo.fusedRatios.resize(topo.physicalCores, 50);
    topo.fusedVidsMv.resize(topo.physicalCores, 1150);

    for (unsigned i = 0u; i < topo.physicalCores; ++i) {
        topo.coreTypes[i] = (i < topo.pCoreCount) ? 1u : 0u;
        topo.physIds[i] = i;
        topo.ccdOfCore[i] = (topo.ccdCount > 1u) ? ((i * topo.ccdCount) / topo.physicalCores) : 0u;
    }

    if (opts.hasValue("--fused-ratios")) {
        std::vector<int> ratios;
        if (!parseCsvInts(opts.getString("--fused-ratios"), ratios, 1, 255, "--fused-ratios", errorOut)) {
            return false;
        }
        for (std::size_t i = 0; i < topo.fusedRatios.size() && i < ratios.size(); ++i) {
            topo.fusedRatios[i] = ratios[i];
        }
    }
    if (opts.hasValue("--fused-vids")) {
        std::vector<int> vids;
        if (!parseCsvInts(opts.getString("--fused-vids"), vids, 400, 2500, "--fused-vids", errorOut)) {
            return false;
        }
        for (std::size_t i = 0; i < topo.fusedVidsMv.size() && i < vids.size(); ++i) {
            topo.fusedVidsMv[i] = vids[i];
        }
    }
    if (opts.hasValue("--favored")) {
        std::vector<int> fav;
        if (!parseCsvInts(opts.getString("--favored"), fav, 0, 255, "--favored", errorOut)) {
            return false;
        }
        topo.favoredIndices = fav;
    }
    return true;
}

std::string readCpuidBrandString(R8LowLevelBus &bus) {
    const CpuIdReply maxExt = bus.cpuid(0u, 0x80000000u, 0u);
    if (maxExt.error != 0 || maxExt.words[0] < 0x80000004u) return std::string();
    std::string raw;
    raw.reserve(48u);
    for (std::uint32_t leaf = 0x80000002u; leaf <= 0x80000004u; ++leaf) {
        const CpuIdReply r = bus.cpuid(0u, leaf, 0u);
        if (r.error != 0) return std::string();
        for (int w = 0; w < 4; ++w) {
            for (int b = 0; b < 4; ++b) {
                const char ch = static_cast<char>((r.words[w] >> (b * 8)) & 0xffu);
                if (ch != '\0') raw.push_back(ch);
            }
        }
    }
    return trimAsciiCopy(raw);
}

std::string readCpuidVendorString(R8LowLevelBus &bus) {
    const CpuIdReply r = bus.cpuid(0u, 0u, 0u);
    if (r.error != 0) return std::string();
    const std::uint32_t order[3] = {r.words[1], r.words[3], r.words[2]};
    std::string out;
    out.reserve(12u);
    for (int i = 0; i < 3; ++i) {
        for (int b = 0; b < 4; ++b) {
            const char ch = static_cast<char>((order[i] >> (b * 8)) & 0xffu);
            if (ch != '\0') out.push_back(ch);
        }
    }
    return out;
}

unsigned detectLiveCoreCount(R8LowLevelBus &bus) {
    const CpuIdReply r0 = bus.cpuid(0u, 0u, 0u);
    if (r0.error == 0) {
        const std::uint32_t maxLeaf = r0.words[0];
        const std::uint32_t leaves[2] = {0x1Fu, 0x0Bu};
        for (int li = 0; li < 2; ++li) {
            const std::uint32_t leaf = leaves[li];
            if (maxLeaf < leaf) continue;
            unsigned smtWidth = 0u;
            unsigned maxLogical = 0u;
            for (std::uint32_t sub = 0u; sub < 16u; ++sub) {
                const CpuIdReply r = bus.cpuid(0u, leaf, sub);
                if (r.error != 0) break;
                const std::uint32_t levelType = (r.words[2] >> 8) & 0xffu;
                const std::uint32_t levelCount = r.words[1] & 0xffffu;
                if (levelType == 0u || levelCount == 0u) break;
                if (levelType == 1u) smtWidth = levelCount;
                if (levelCount > maxLogical) maxLogical = levelCount;
            }
            if (maxLogical > 0u) {
                const unsigned div = (smtWidth > 0u) ? smtWidth : 1u;
                const unsigned phys = maxLogical / div;
                return (phys > 0u) ? phys : maxLogical;
            }
        }
    }
#ifdef __linux__
    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (online > 0 && online <= 512) {
        return static_cast<unsigned>(online);
    }
#endif
    return 0u;
}

class FileProfileStore final : public R8ProfileStore {
public:
    int readBytes(const std::string &path, std::vector<std::uint8_t> &out) override {
        std::string err;
        return r9ReadCaptureFileBytes(path, out, err, kR9MaxCaptureFileBytes);
    }

    int writeBytes(const std::string &path, const std::vector<std::uint8_t> &data) override {
        if (path.empty() || path.find('\0') != std::string::npos) return -EINVAL;
        std::ofstream os(path.c_str(), std::ios::binary | std::ios::trunc);
        if (!os) return -EACCES;
        if (!data.empty()) {
            os.write(reinterpret_cast<const char *>(data.data()),
                     static_cast<std::streamsize>(data.size()));
        }
        os.flush();
        if (!os) return -EIO;
        return 0;
    }
};

class StaticPlatformEnv final : public R8PlatformEnv {
public:
    StaticPlatformEnv(const std::string &mobo, const std::string &brand)
        : mobo_(mobo), brand_(brand) {}

    std::string motherboardName() const override { return mobo_; }
    std::string cpuBrandString() const override { return brand_; }
    bool isProcessRunning(const std::string &) const override { return false; }

private:
    std::string mobo_;
    std::string brand_;
};

int runOfflineCaptureDecode(const std::string &subcommand,
                            const std::string &capturePath,
                            std::ostream &out) {
    std::string jsonText;
    std::string ioErr;
    const int readRc = r9ReadCaptureFileText(capturePath, jsonText, ioErr);
    if (readRc != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, readRc, ioErr, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"capture_file", quote(capturePath)}
        });
    }

    const BoardPanelResult decoded = decodeBoardPanelCapture(jsonText);
    std::vector<std::string> fieldItems;
    fieldItems.reserve(decoded.fields.size());
    for (std::size_t i = 0; i < decoded.fields.size(); ++i) {
        const BoardPanelField &f = decoded.fields[i];
        fieldItems.push_back(object({
            {"control", quote(f.control)},
            {"label", quote(f.label)},
            {"raw", quote(f.raw)},
            {"display", quote(f.display)},
            {"visible", boolean(f.visible)}
        }));
    }

    std::vector<std::string> editItems;
    editItems.reserve(decoded.panelTextEdits.size());
    for (std::size_t i = 0; i < decoded.panelTextEdits.size(); ++i) {
        const BoardPanelTextEdit &e = decoded.panelTextEdits[i];
        editItems.push_back(object({
            {"control", quote(e.control)},
            {"label", quote(e.label)},
            {"value", quote(e.value)}
        }));
    }

    const Fields data = {
        {"subcommand", quote(subcommand)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"capture_file", quote(capturePath)},
        {"board", quote(decoded.board)},
        {"panel", quote(decoded.panel)},
        {"action", quote(decoded.action)},
        {"detail", quote(decoded.detail)},
        {"dmi_product", quote(decoded.dmiProduct)},
        {"pci_vendor", quote(r9HexString(decoded.pciVendor, 2u))},
        {"field_count", number(static_cast<double>(decoded.fields.size()))},
        {"fields", array(fieldItems)},
        {"panel_text_edits", array(editItems)}
    };
    if (decoded.error != 0) {
        const std::string msg = decoded.detail.empty() ? r9ErrnoMessage(decoded.error) : decoded.detail;
        return r9EmitEnvelope(out, kCmdName, 3, decoded.error, msg, data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

int guardIntelLiveHost(const R9LiveTransportBundle &bundle,
                       std::ostream &out,
                       const std::string &subcommand,
                       const Fields &extraFields = Fields()) {
    std::string vendor;
    const int intelRc = r9RequireIntelLiveHost(bundle, &vendor);
    if (intelRc == 0) return 0;
    Fields data = {
        {"subcommand", quote(subcommand)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(false)},
        {"cpu_vendor", quote(vendor)}
    };
    for (std::size_t i = 0; i < extraFields.size(); ++i) {
        data.push_back(extraFields[i]);
    }
    const std::string msg = "Intel-only command refused on non-Intel host (" + vendor + ")";
    return r9EmitEnvelope(out, kCmdName, 3, -ENODEV, msg, data);
}

int guardIntelLiveGen(const R9LiveTransportBundle &bundle,
                      std::uint32_t allowedMask,
                      std::ostream &out,
                      const std::string &subcommand,
                      const std::string &requiredGenLabel,
                      const Fields &extraFields = Fields()) {
    const int hostRc = guardIntelLiveHost(bundle, out, subcommand, extraFields);
    if (hostRc != 0) return hostRc;
    std::string detail;
    const int genRc = r9RequireIntelLiveGen(bundle, allowedMask, &detail);
    if (genRc == 0) return 0;
    Fields data = {
        {"subcommand", quote(subcommand)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(false)},
        {"host_cpu_gen", quote(detail)},
        {"required_gen", quote(requiredGenLabel)}
    };
    for (std::size_t i = 0; i < extraFields.size(); ++i) {
        data.push_back(extraFields[i]);
    }
    const std::string msg = "Command '" + subcommand + "' requires " + requiredGenLabel +
                            " (refused on " + (detail.empty() ? std::string("unsupported host") : detail) + ")";
    return r9EmitEnvelope(out, kCmdName, 3, -ENODEV, msg, data);
}

// ---------------------------------------------------------------------------
// 1. launch-audit
// ---------------------------------------------------------------------------
int handleLaunchAudit(const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--live",
        "--is-amd", "--is-nvl", "--is-gnr-sp", "--is-arl", "--is-adl",
        "--nvl-oc-lock", "--nvl-oc-disabled", "--nvl-oc-optin-disabled"
    };
    const std::vector<std::string> keys = {
        "--capture", "--cores", "--hedt-id", "--host-vendor", "--host-device", "--mode"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("launch-audit")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("launch-audit")}});
    }
    R84S04aMode mode = R84S04aMode::SafeHardwareWrite;
    if (!parseS04aModeOpt(opts, mode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("launch-audit")}});
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--live")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Conflicting options: --capture and --live",
                                  {{"subcommand", quote("launch-audit")}});
        }
        return runOfflineCaptureDecode("launch-audit", opts.getString("--capture"), out);
    }

    std::uint64_t coreCount = 8u;
    std::int64_t hedtId = -1;
    std::uint64_t hostVendor = 0x8086u;
    std::uint64_t hostDevice = 0u;
    if (!opts.getUInt64("--cores", coreCount, err, 512u, false, 8u) ||
        !opts.getInt64("--hedt-id", hedtId, err, -1, 255, false, -1) ||
        !opts.getHex64("--host-vendor", hostVendor, err, 0xffffu, false, 0x8086u) ||
        !opts.getHex64("--host-device", hostDevice, err, 0xffffu, false, 0u)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("launch-audit")}});
    }

    ControlsLaunchContext ctx;
    ctx.isAmd = opts.hasFlag("--is-amd");
    ctx.isNvl = opts.hasFlag("--is-nvl");
    ctx.isGnrSp = opts.hasFlag("--is-gnr-sp");
    ctx.isArl = opts.hasFlag("--is-arl");
    ctx.isAdl = opts.hasFlag("--is-adl");
    ctx.coreCount = static_cast<unsigned>(coreCount);
    ctx.intelHedtId = static_cast<int>(hedtId);
    ctx.nvlOcLock = opts.hasFlag("--nvl-oc-lock");
    ctx.nvlOcEnabled = !opts.hasFlag("--nvl-oc-disabled");
    ctx.nvlOcOptIn = !opts.hasFlag("--nvl-oc-optin-disabled");

    bool hardwareAccessed = false;
    bool pci461dFound = false;
    std::string cpuidVendor;
    std::uint32_t leaf1Eax = 0u;
    std::vector<PciIdEntry> pciDevs;

    if (opts.hasFlag("--live")) {
        R9CliLazyHardware hw(factory);
        R9LiveTransportBundle bundle;
        const int acqRc = hw.acquire(bundle, &err);
        if (acqRc != 0 || !bundle.hasLowLevel()) {
            const int rc = acqRc != 0 ? acqRc : -ENODEV;
            return r9EmitEnvelope(out, kCmdName, 3, rc,
                                  err.empty() ? r9ErrnoMessage(rc) : err,
                                  {{"subcommand", quote("launch-audit")},
                                   {"offline", boolean(false)},
                                   {"hardware_accessed", boolean(false)}});
        }
        hardwareAccessed = true;
        cpuidVendor = readCpuidVendorString(*bundle.lowLevel);
        std::uint32_t vidDid = 0u;
        const int pciRc = bundle.lowLevel->pciRead(0u, 0u, 0u, 0x00u, 4, vidDid);
        if (pciRc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, pciRc,
                                  "Failed to read PCI 0:0:0 vendor/device: " + r9ErrnoMessage(pciRc),
                                  {{"subcommand", quote("launch-audit")},
                                   {"offline", boolean(false)},
                                   {"hardware_accessed", boolean(true)}});
        }
        if (!opts.hasValue("--host-vendor")) hostVendor = vidDid & 0xffffu;
        if (!opts.hasValue("--host-device")) hostDevice = (vidDid >> 16) & 0xffffu;
        pciDevs.push_back(PciIdEntry(static_cast<std::uint16_t>(hostVendor),
                                     static_cast<std::uint16_t>(hostDevice)));

        if (!opts.hasFlag("--is-amd") &&
            (hostVendor == 0x1022u || cpuidVendor == "AuthenticAMD")) {
            ctx.isAmd = true;
        }
        if (!ctx.isAmd) {
            std::uint32_t dev4 = 0u;
            if (bundle.lowLevel->pciRead(0u, 4u, 0u, 0x00u, 4, dev4) == 0) {
                const std::uint16_t v4 = static_cast<std::uint16_t>(dev4 & 0xffffu);
                const std::uint16_t d4 = static_cast<std::uint16_t>((dev4 >> 16) & 0xffffu);
                pci461dFound = (v4 == 0x8086u && d4 == 0x461du);
                pciDevs.push_back(PciIdEntry(v4, d4));
            }

            std::uint32_t cpuFam = 0u;
            std::uint32_t cpuMod = 0u;
            const CpuIdReply r1 = bundle.lowLevel->cpuid(0u, 1u, 0u);
            if (r1.error == 0 && r1.words[0] != 0u) {
                leaf1Eax = r1.words[0];
                const std::uint32_t baseFam = (leaf1Eax >> 8) & 0x0Fu;
                const std::uint32_t extFam  = (leaf1Eax >> 20) & 0xFFu;
                const std::uint32_t baseMod = (leaf1Eax >> 4) & 0x0Fu;
                const std::uint32_t extMod  = (leaf1Eax >> 16) & 0x0Fu;
                cpuFam = (baseFam == 0x0Fu) ? (baseFam + extFam) : baseFam;
                cpuMod = (baseFam == 0x06u || baseFam == 0x0Fu) ? ((extMod << 4) | baseMod) : baseMod;
            }

            bool sawHedt3251 = false;
            if (leaf1Eax != 0u && bundle.pciSysfs) {
                std::vector<MockPciSysfsDevice> sysDevs;
                if (bundle.pciSysfs->listPciDevices(sysDevs) == 0) {
                    for (std::size_t i = 0u; i < sysDevs.size(); ++i) {
                        if (!sysDevs[i].readable) continue;
                        if (matchPciSysfsIds(sysDevs[i].vendorText, sysDevs[i].deviceText,
                                             0x8086u, 0x3251u, R84S04aMode::SafeHardwareWrite)) {
                            sawHedt3251 = true;
                        }
                        if (matchPciSysfsIds(sysDevs[i].vendorText, sysDevs[i].deviceText,
                                             0x8086u, 0x3258u, R84S04aMode::SafeHardwareWrite)) {
                            pciDevs.push_back(PciIdEntry(0x8086u, 0x3258u));
                        }
                    }
                }
            }

            const bool explicitGen = opts.hasFlag("--is-nvl") || opts.hasFlag("--is-gnr-sp") ||
                                     opts.hasFlag("--is-arl") || opts.hasFlag("--is-adl");
            const std::uint16_t hv = static_cast<std::uint16_t>(hostVendor);
            const std::uint16_t hd = static_cast<std::uint16_t>(hostDevice);
            if (!explicitGen) {
                if (hv == 0x8086u && hd >= 0xD700u && hd <= 0xD740u) {
                    ctx.isNvl = true;
                } else if (detectGnrSpR8(hv, hd, pciDevs, leaf1Eax)) {
                    ctx.isGnrSp = true;
                } else if ((hv == 0x8086u && hd >= 0x7D00u && hd <= 0x7FFFu) ||
                           (cpuFam == 6u && (cpuMod == 0xC5u || cpuMod == 0xC6u || cpuMod == 0xB5u))) {
                    ctx.isArl = true;
                } else if ((hv == 0x8086u &&
                            (hd == 0x4648u || hd == 0x4660u || hd == 0x4668u ||
                             (hd >= 0xA700u && hd <= 0xA780u))) ||
                           (cpuFam == 6u &&
                            (cpuMod == 0x97u || cpuMod == 0x9Au || cpuMod == 0xBEu ||
                             cpuMod == 0xB7u || cpuMod == 0xBAu || cpuMod == 0xBFu))) {
                    ctx.isAdl = true;
                }
            }
            if (!opts.hasValue("--hedt-id")) {
                if ((cpuFam == 6u && (cpuMod == 0x8Fu || cpuMod == 0xCFu)) || sawHedt3251) {
                    ctx.intelHedtId = 0;
                }
            }
            if (!opts.hasValue("--cores") && leaf1Eax != 0u) {
                const unsigned liveCores = detectLiveCoreCount(*bundle.lowLevel);
                if (liveCores > 0u) {
                    ctx.coreCount = liveCores;
                }
            }
        }
    } else {
        if (hostDevice != 0u) {
            pciDevs.push_back(PciIdEntry(static_cast<std::uint16_t>(hostVendor),
                                         static_cast<std::uint16_t>(hostDevice)));
        }
    }

    const bool gnrSpR8 = detectGnrSpR8(static_cast<std::uint16_t>(hostVendor),
                                       static_cast<std::uint16_t>(hostDevice),
                                       pciDevs,
                                       leaf1Eax);
    const bool gnrSpLegacy = detectGnrSpLegacy(pciDevs);
    const ControlsLaunchDecision dec = resolveControlsLaunch(ctx);

    const Fields ctxFields = {
        {"is_amd", boolean(ctx.isAmd)},
        {"is_nvl", boolean(ctx.isNvl)},
        {"is_gnr_sp", boolean(ctx.isGnrSp)},
        {"is_arl", boolean(ctx.isArl)},
        {"is_adl", boolean(ctx.isAdl)},
        {"core_count", number(static_cast<double>(ctx.coreCount))},
        {"intel_hedt_id", number(static_cast<double>(ctx.intelHedtId))},
        {"nvl_oc_lock", boolean(ctx.nvlOcLock)},
        {"nvl_oc_enabled", boolean(ctx.nvlOcEnabled)},
        {"nvl_oc_optin", boolean(ctx.nvlOcOptIn)}
    };

    const Fields data = {
        {"subcommand", quote("launch-audit")},
        {"offline", boolean(!hardwareAccessed)},
        {"hardware_accessed", boolean(hardwareAccessed)},
        {"mode", quote(mode == R84S04aMode::SafeHardwareWrite ? "safe" : "replay")},
        {"host_vendor", quote(r9HexString(hostVendor, 2u))},
        {"host_device", quote(r9HexString(hostDevice, 2u))},
        {"cpuid_vendor", quote(cpuidVendor)},
        {"pci_461d_found", boolean(pci461dFound)},
        {"gnr_sp_r8", boolean(gnrSpR8)},
        {"gnr_sp_legacy", boolean(gnrSpLegacy)},
        {"launch_error", number(static_cast<double>(dec.error))},
        {"launched", boolean(dec.launched)},
        {"restricted_read_only", boolean(dec.restrictedReadOnly)},
        {"target_class", quote(dec.targetClass)},
        {"warning_shown", boolean(dec.warningShown)},
        {"warning_title", quote(dec.warningTitle)},
        {"warning_body", quote(dec.warningBody)},
        {"quit_on_close", boolean(dec.quitOnClose)},
        {"delete_on_close", boolean(dec.deleteOnClose)},
        {"context", object(ctxFields)}
    };
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 2. nvl-status
// ---------------------------------------------------------------------------
int handleNvlStatus(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--init-probe", "--lvr-only"};
    const std::vector<std::string> keys = {
        "--capture", "--mchbar", "--regbar", "--cpu",
        "--lvr-raw", "--lvr-idx", "--lvr-base-mv", "--max-polls", "--mode"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("nvl-status")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("nvl-status")}});
    }
    R84S04aMode mode = R84S04aMode::SafeHardwareWrite;
    if (!parseS04aModeOpt(opts, mode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("nvl-status")}});
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureDecode("nvl-status", opts.getString("--capture"), out);
    }

    std::uint64_t mchbar = 0xfed10000ULL;
    std::uint64_t regbar = NovaLakeCpu::kDefaultRegbar;
    std::uint64_t cpuIdx = 0u;
    std::uint64_t lvrRaw = 0u;
    std::uint64_t lvrIdx = 0u;
    std::uint64_t lvrBaseMv = NovaLakeCpu::kDefaultLvrBaseMv;
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;

    if (!opts.getHex64("--mchbar", mchbar, err, ~static_cast<std::uint64_t>(0), false, 0xfed10000ULL) ||
        !opts.getHex64("--regbar", regbar, err, ~static_cast<std::uint64_t>(0), false, NovaLakeCpu::kDefaultRegbar) ||
        !opts.getUInt64("--cpu", cpuIdx, err, 1024u, false, 0u) ||
        !opts.getUInt64("--lvr-raw", lvrRaw, err, 0xffffffffu, false, 0u) ||
        !opts.getUInt64("--lvr-idx", lvrIdx, err, 0xffffffffu, false, 0u) ||
        !opts.getUInt64("--lvr-base-mv", lvrBaseMv, err, 5000u, false, NovaLakeCpu::kDefaultLvrBaseMv) ||
        !opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("nvl-status")}});
    }
    if (maxPolls == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "--max-polls must be >= 1",
                              {{"subcommand", quote("nvl-status")}});
    }

    NovaLakeCpu nvl(mchbar, regbar, static_cast<std::uint32_t>(lvrBaseMv));

    if (opts.hasFlag("--lvr-only")) {
        std::uint32_t outMv = 0u;
        bool q13Oob = false;
        const int rc = nvl.getLvrTarget(static_cast<std::uint32_t>(lvrRaw),
                                        static_cast<std::uint32_t>(lvrIdx),
                                        outMv, mode, &q13Oob);
        const Fields data = {
            {"subcommand", quote("nvl-status")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"lvr_raw", number(static_cast<double>(lvrRaw))},
            {"lvr_idx", number(static_cast<double>(lvrIdx))},
            {"lvr_base_mv", number(static_cast<double>(lvrBaseMv))},
            {"lvr_target_mv", number(static_cast<double>(outMv))},
            {"q13_oob_witnessed", boolean(q13Oob)}
        };
        if (rc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, rc,
                                  "GetLvrTarget out-of-bounds index (Q13 guarded)", data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int rc = acqRc != 0 ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              err.empty() ? r9ErrnoMessage(rc) : err,
                              {{"subcommand", quote("nvl-status")},
                               {"offline", boolean(false)},
                               {"hardware_accessed", boolean(false)}});
    }

    const int genRc = guardIntelLiveGen(bundle, kIntelGenNvl, out, "nvl-status", "Nova Lake");
    if (genRc != 0) return genRc;

    NovaLakeInitResult initRes;
    bool didInitProbe = false;
    if (opts.hasFlag("--init-probe")) {
        didInitProbe = true;
        initRes = nvl.init(*bundle.lowLevel, mode, static_cast<unsigned>(maxPolls));
        if (initRes.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, initRes.error,
                                  "NovaLakeCpu::init failed: " + r9ErrnoMessage(initRes.error),
                                  {{"subcommand", quote("nvl-status")},
                                   {"offline", boolean(false)},
                                   {"hardware_accessed", boolean(true)},
                                   {"mchbar", quote(r9HexString(nvl.mchbarBase(), 8u))}});
        }
    }

    std::uint64_t saPerf = 0u;
    std::uint32_t ipuRatio = 0u;
    std::uint32_t savVidMv = 0u;
    std::uint64_t saPll = 0u;
    std::uint32_t bandgapBit = 0u;
    std::uint32_t qclkRatio = 0u;
    std::uint32_t geardownBit = 0u;
    NovaLakeDllBwCb dll;
    double coreFreqMhz = 0.0;
    int coreVidMv = 0;

    int rc = nvl.getSaPerfStatus(*bundle.lowLevel, saPerf);
    if (rc == 0) rc = nvl.getIpuRatio(*bundle.lowLevel, ipuRatio);
    if (rc == 0) rc = nvl.getSavVid(*bundle.lowLevel, savVidMv);
    if (rc == 0) rc = nvl.getSaPllStatus(*bundle.lowLevel, saPll);
    if (rc == 0) rc = nvl.bandgapBypass(*bundle.lowLevel, bandgapBit);
    if (rc == 0) rc = nvl.getMemssQclkRatio(*bundle.lowLevel, qclkRatio);
    if (rc == 0) rc = nvl.getGeardown(*bundle.lowLevel, geardownBit);
    if (rc == 0) rc = nvl.getDllBwCb(*bundle.lowLevel, dll);
    if (rc == 0) rc = rdCorePllRatioVoltageNew(*bundle.lowLevel, static_cast<unsigned>(cpuIdx),
                                               coreFreqMhz, coreVidMv);
    if (rc != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              "Nova Lake telemetry read failed: " + r9ErrnoMessage(rc),
                              {{"subcommand", quote("nvl-status")},
                               {"offline", boolean(false)},
                               {"hardware_accessed", boolean(true)},
                               {"mchbar", quote(r9HexString(nvl.mchbarBase(), 8u))}});
    }

    const unsigned saPllSafByte = static_cast<unsigned>((saPll >> 56) & 0xffu);
    const unsigned saPllSafRatio = (saPllSafByte == 0u) ? 48u : saPllSafByte;
    const unsigned saPllSaRatio = static_cast<unsigned>((static_cast<std::uint32_t>(saPll) >> 24) & 0xffu);

    Fields data = {
        {"subcommand", quote("nvl-status")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"init_probed", boolean(didInitProbe)},
        {"mchbar", quote(r9HexString(nvl.mchbarBase(), 8u))},
        {"regbar", quote(r9HexString(nvl.regbar(), 8u))},
        {"sa_perf_status", quote(r9HexString(saPerf, 8u))},
        {"ipu_ratio", number(static_cast<double>(ipuRatio))},
        {"sav_vid_mv", number(static_cast<double>(savVidMv))},
        {"sa_pll_status", quote(r9HexString(saPll, 8u))},
        {"sa_pll_saf_ratio", number(static_cast<double>(saPllSafRatio))},
        {"sa_pll_sa_ratio", number(static_cast<double>(saPllSaRatio))},
        {"bandgap_bypass", number(static_cast<double>(bandgapBit))},
        {"memss_qclk_ratio", number(static_cast<double>(qclkRatio))},
        {"geardown", number(static_cast<double>(geardownBit))},
        {"dll_bw", number(static_cast<double>(dll.bw))},
        {"dll_cb1", number(static_cast<double>(dll.cb1))},
        {"dll_cb2", number(static_cast<double>(dll.cb2))},
        {"core_pll_cpu", number(static_cast<double>(cpuIdx))},
        {"core_pll_freq_mhz", number(coreFreqMhz)},
        {"core_pll_vid_mv", number(static_cast<double>(coreVidMv))}
    };

    if (didInitProbe) {
        data.push_back(std::make_pair(std::string("pci_461d_found"), boolean(initRes.pci461dFound)));
        data.push_back(std::make_pair(std::string("ocmb_0005_data"),
                                      quote(r9HexString(initRes.ocmb0005Data, 4u))));
        data.push_back(std::make_pair(std::string("ocmb_0205_data"),
                                      quote(r9HexString(initRes.ocmb0205Data, 4u))));
    }

    if (opts.hasValue("--lvr-raw") || opts.hasValue("--lvr-idx")) {
        std::uint32_t outMv = 0u;
        bool q13Oob = false;
        const int lvrRc = nvl.getLvrTarget(static_cast<std::uint32_t>(lvrRaw),
                                           static_cast<std::uint32_t>(lvrIdx),
                                           outMv, mode, &q13Oob);
        data.push_back(std::make_pair(std::string("lvr_target_mv"), number(static_cast<double>(outMv))));
        data.push_back(std::make_pair(std::string("q13_oob_witnessed"), boolean(q13Oob)));
        if (lvrRc != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, lvrRc,
                                  "GetLvrTarget out-of-bounds index (Q13 guarded)", data);
        }
    }

    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 3. gnr-vidtable
// ---------------------------------------------------------------------------
int handleGnrVidTable(const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--live", "--is-nvl"};
    const std::vector<std::string> keys = {
        "--capture", "--cores", "--core-vids", "--core-ratios",
        "--ring-vids", "--ring-ratios", "--favored", "--max-polls"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("gnr-vidtable")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("gnr-vidtable")}});
    }
    if (opts.hasValue("--capture")) {
        if (opts.hasFlag("--live")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Conflicting options: --capture and --live",
                                  {{"subcommand", quote("gnr-vidtable")}});
        }
        return runOfflineCaptureDecode("gnr-vidtable", opts.getString("--capture"), out);
    }

    std::uint64_t coreCount = 4u;
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    if (!opts.getUInt64("--cores", coreCount, err, 256u, false, 4u) ||
        !opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("gnr-vidtable")}});
    }
    if (coreCount == 0u || maxPolls == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "--cores and --max-polls must be >= 1",
                              {{"subcommand", quote("gnr-vidtable")}});
    }

    std::vector<double> coreVids;
    std::vector<int> coreRatios;
    std::vector<double> ringVids;
    std::vector<int> ringRatios;
    std::vector<int> favored;

    if (opts.hasValue("--core-vids") &&
        !parseCsvDoubles(opts.getString("--core-vids"), coreVids, "--core-vids", err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("gnr-vidtable")}});
    }
    if (opts.hasValue("--core-ratios") &&
        !parseCsvInts(opts.getString("--core-ratios"), coreRatios, 0, 255, "--core-ratios", err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("gnr-vidtable")}});
    }
    if (opts.hasValue("--ring-vids") &&
        !parseCsvDoubles(opts.getString("--ring-vids"), ringVids, "--ring-vids", err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("gnr-vidtable")}});
    }
    if (opts.hasValue("--ring-ratios") &&
        !parseCsvInts(opts.getString("--ring-ratios"), ringRatios, 0, 255, "--ring-ratios", err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("gnr-vidtable")}});
    }
    if (opts.hasValue("--favored") &&
        !parseCsvInts(opts.getString("--favored"), favored, 0, 255, "--favored", err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("gnr-vidtable")}});
    }

    bool hardwareAccessed = false;
    if (opts.hasFlag("--live")) {
        R9CliLazyHardware hw(factory);
        R9LiveTransportBundle bundle;
        const int acqRc = hw.acquire(bundle, &err);
        if (acqRc != 0 || !bundle.hasLowLevel()) {
            const int rc = acqRc != 0 ? acqRc : -ENODEV;
            return r9EmitEnvelope(out, kCmdName, 3, rc,
                                  err.empty() ? r9ErrnoMessage(rc) : err,
                                  {{"subcommand", quote("gnr-vidtable")},
                                   {"offline", boolean(false)},
                                   {"hardware_accessed", boolean(false)}});
        }
        const bool isNvl = opts.hasFlag("--is-nvl");
        const std::uint32_t allowedGen = isNvl
                                             ? static_cast<std::uint32_t>(kIntelGenNvl)
                                             : static_cast<std::uint32_t>(kIntelGenGnr | kIntelGenNvl);
        const std::string genLabel = isNvl ? "Nova Lake" : "Granite Rapids / Nova Lake";
        const int genRc = guardIntelLiveGen(bundle, allowedGen, out, "gnr-vidtable", genLabel);
        if (genRc != 0) return genRc;
        hardwareAccessed = true;
        R8CoreTopology topo;
        topo.physicalCores = static_cast<unsigned>(coreCount);
        topo.physIds.resize(topo.physicalCores);
        for (unsigned i = 0u; i < topo.physicalCores; ++i) topo.physIds[i] = i;

        coreVids.clear();
        coreRatios.clear();
        for (unsigned i = 0u; i < topo.physicalCores; ++i) {
            std::uint8_t fusedRatio = 0u;
            int rc = rdFusedPcRatio(*bundle.lowLevel, topo, i, isNvl, fusedRatio,
                                    static_cast<unsigned>(maxPolls));
            if (rc != 0) {
                return r9EmitEnvelope(out, kCmdName, 3, rc,
                                      "Failed reading fused ratio for core " + std::to_string(i),
                                      {{"subcommand", quote("gnr-vidtable")},
                                       {"offline", boolean(false)},
                                       {"hardware_accessed", boolean(true)}});
            }
            double freqMhz = 0.0;
            int vidMv = 0;
            rc = rdCorePllRatioVoltageNew(*bundle.lowLevel, i, freqMhz, vidMv);
            if (rc != 0) {
                return r9EmitEnvelope(out, kCmdName, 3, rc,
                                      "Failed reading MSR 0x196 VID for core " + std::to_string(i),
                                      {{"subcommand", quote("gnr-vidtable")},
                                       {"offline", boolean(false)},
                                       {"hardware_accessed", boolean(true)}});
            }
            coreRatios.push_back(static_cast<int>(fusedRatio));
            coreVids.push_back(static_cast<double>(vidMv));
        }
        if (ringRatios.empty() && ringVids.empty()) {
            std::uint64_t msr620 = 0u;
            if (bundle.lowLevel->msrRead(0u, 0x620u, msr620) == 0) {
                ringRatios.push_back(static_cast<int>(msr620 & 0x7fu));
                ringVids.push_back(950.0);
            }
        }
    } else {
        if (coreVids.empty() && coreRatios.empty()) {
            coreVids = {1120.0, 1180.0};
            coreRatios = {55, 54};
            if (favored.empty()) favored = {0};
        }
        if (ringVids.empty() && ringRatios.empty()) {
            ringVids = {950.0};
            ringRatios = {40};
        }
    }

    const GnrVidTableModel model = buildGnrVidTable(coreVids, coreRatios, ringVids, ringRatios, favored);
    if (model.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, model.error,
                              "Mismatched VID/ratio vector lengths for gnr-vidtable",
                              {{"subcommand", quote("gnr-vidtable")},
                               {"offline", boolean(!hardwareAccessed)},
                               {"hardware_accessed", boolean(hardwareAccessed)}});
    }

    auto serializeRows = [](const std::vector<GnrVidTableRow> &rows) -> std::vector<std::string> {
        std::vector<std::string> items;
        items.reserve(rows.size());
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const GnrVidTableRow &r = rows[i];
            items.push_back(object({
                {"index", number(static_cast<double>(r.index))},
                {"favored", boolean(r.favored)},
                {"label", quote(r.label)},
                {"ratio", number(static_cast<double>(r.ratio))},
                {"vid_mv", number(r.vidMv)}
            }));
        }
        return items;
    };

    const Fields data = {
        {"subcommand", quote("gnr-vidtable")},
        {"offline", boolean(!hardwareAccessed)},
        {"hardware_accessed", boolean(hardwareAccessed)},
        {"window_title", quote(model.windowTitle)},
        {"tab_names", array({quote(model.tabNames[0]), quote(model.tabNames[1])})},
        {"width_reference_label", quote(model.widthReferenceLabel)},
        {"core_count", number(static_cast<double>(model.coreRows.size()))},
        {"ring_count", number(static_cast<double>(model.ringRows.size()))},
        {"core_rows", array(serializeRows(model.coreRows))},
        {"ring_rows", array(serializeRows(model.ringRows))}
    };
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 4. apply-voltage (--apply REQUIRED)
// ---------------------------------------------------------------------------
int handleApplyVoltage(const std::vector<std::string> &args,
                       std::ostream &out,
                       const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--additional-fivr"};
    const std::vector<std::string> keys = {
        "--capture", "--family", "--domain", "--vmode", "--mv", "--vlimits",
        "--max-polls", "--mode", "--cores", "--logical-cores", "--p-cores", "--e-cores", "--ccds"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-voltage")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("apply-voltage")}});
    }
    R84S04aMode mode = R84S04aMode::SafeHardwareWrite;
    if (!parseS04aModeOpt(opts, mode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-voltage")}});
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureDecode("apply-voltage", opts.getString("--capture"), out);
    }

    const std::string family = opts.getString("--family", "ctl6");
    if (family != "ctl6" && family != "ctl5" && family != "ctl2" && family != "ctl3") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Invalid --family (expected ctl6, ctl5, ctl2, or ctl3): " + family,
                              {{"subcommand", quote("apply-voltage")}});
    }

    R8CoreTopology topo;
    if (!buildTopologyFromOpts(opts, topo, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-voltage")}});
    }
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    if (!opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls) || maxPolls == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              err.empty() ? "--max-polls must be >= 1" : err,
                              {{"subcommand", quote("apply-voltage")}});
    }

    std::uint64_t domainIdx = 0u;
    IntelVoltageMode vmode = IntelVoltageMode::Adaptive;
    const std::string vmodeStr = opts.getString("--vmode", "adaptive");
    if (vmodeStr == "adaptive") vmode = IntelVoltageMode::Adaptive;
    else if (vmodeStr == "manual") vmode = IntelVoltageMode::Manual;
    else if (vmodeStr == "offset") vmode = IntelVoltageMode::Offset;
    else {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Invalid --vmode (expected adaptive, manual, or offset): " + vmodeStr,
                              {{"subcommand", quote("apply-voltage")}});
    }

    std::array<std::uint32_t, 7> vlimits{};
    std::string mvText;
    std::string domainName;
    const bool ctl3VlimitsMode = (family == "ctl3" && opts.hasValue("--vlimits"));
    if (family == "ctl3" && !opts.hasValue("--vlimits") && !opts.hasValue("--mv")) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Family ctl3 requires --vlimits (7 mV values) or --domain + --mv",
                              {{"subcommand", quote("apply-voltage")}});
    }
    if (ctl3VlimitsMode) {
        std::vector<int> vals;
        if (!parseCsvInts(opts.getString("--vlimits"), vals, 0, 3000, "--vlimits", err) ||
            vals.size() != 7u) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  err.empty() ? "--vlimits requires exactly 7 values" : err,
                                  {{"subcommand", quote("apply-voltage")}});
        }
        for (std::size_t i = 0; i < 7u; ++i) vlimits[i] = static_cast<std::uint32_t>(vals[i]);
        domainName = "ARL VLimit domains {0,1,2,4,6,7}";
    } else {
        const auto &domains = (family == "ctl6")
            ? intelCtl6VoltageDomains()
            : ((family == "ctl5")
                   ? intelCtl5VoltageDomains()
                   : ((family == "ctl3")
                          ? intelCtl3VoltageDomains(mode)
                          : intelCtl2VoltageDomains(opts.hasFlag("--additional-fivr"))));
        if (!opts.getUInt64("--domain", domainIdx, err, domains.size() - 1u, true, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-voltage")}});
        }
        if (!opts.hasValue("--mv")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Missing required option: --mv",
                                  {{"subcommand", quote("apply-voltage")}});
        }
        mvText = opts.getString("--mv");
        double mvCheck = 0.0;
        if (mode == R84S04aMode::SafeHardwareWrite && !R9CliOptions::parseDouble(mvText, mvCheck, -2000.0, 4000.0)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Invalid --mv value: " + mvText,
                                  {{"subcommand", quote("apply-voltage")}});
        }
        domainName = domains[static_cast<std::size_t>(domainIdx)];
    }

    const int gateRc = r9RequireApplyFlag(opts, "r9-intel-ctl apply-voltage", err);
    if (gateRc != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, gateRc, err, {
            {"subcommand", quote("apply-voltage")},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int rc = acqRc != 0 ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              err.empty() ? r9ErrnoMessage(rc) : err,
                              {{"subcommand", quote("apply-voltage")},
                               {"hardware_accessed", boolean(false)},
                               {"applied", boolean(false)}});
    }

    const int hostRc = guardIntelLiveHost(bundle, out, "apply-voltage", {
        {"applied", boolean(false)}
    });
    if (hostRc != 0) return hostRc;

    S04aStatus st;
    if (family == "ctl6") {
        IntelCtl6Controller ctl(topo, 0xfed10000ULL, false, static_cast<unsigned>(maxPolls));
        IntelCtl6Deps deps;
        deps.bus = bundle.lowLevel.get();
        st = ctl.onApplyVoltage(deps, static_cast<unsigned>(domainIdx), vmode, mvText, mode);
    } else if (family == "ctl5") {
        IntelCtl5Controller ctl(topo, 0xfed10000ULL, static_cast<unsigned>(maxPolls));
        st = ctl.onApplyVoltage(*bundle.lowLevel, static_cast<unsigned>(domainIdx), vmode, mvText, mode);
    } else if (family == "ctl2") {
        IntelCtl2Controller ctl(topo, opts.hasFlag("--additional-fivr"), false, false,
                                static_cast<unsigned>(maxPolls));
        st = ctl.onApplyVoltage(*bundle.lowLevel, static_cast<unsigned>(domainIdx), vmode, mvText);
    } else if (ctl3VlimitsMode) {
        IntelCtl3Controller ctl(topo, 0xfed10000ULL, static_cast<unsigned>(maxPolls));
        st = ctl.onApplyVLimits(*bundle.lowLevel, vlimits);
    } else {
        IntelCtl3Controller ctl(topo, 0xfed10000ULL, static_cast<unsigned>(maxPolls));
        st = ctl.onApplyVoltage(*bundle.lowLevel, static_cast<unsigned>(domainIdx), vmode, mvText, mode);
    }

    const Fields data = {
        {"subcommand", quote("apply-voltage")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"family", quote(family)},
        {"domain", number(static_cast<double>(domainIdx))},
        {"domain_name", quote(domainName)},
        {"voltage_mode", quote(vmodeStr)},
        {"voltage_mv", quote(mvText)},
        {"applied", boolean(st.error == 0)},
        {"dialog_title", quote(st.dialogTitle)},
        {"dialog_body", quote(st.dialogBody)},
        {"quirks", array(quoteStringVec(st.quirksTriggered))},
        {"ops_log", array(quoteStringVec(st.opsLog))}
    };
    if (st.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, st.error,
                              st.dialogBody.empty() ? r9ErrnoMessage(st.error) : st.dialogBody, data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 5. apply-ratios (--apply REQUIRED)
// ---------------------------------------------------------------------------
int handleApplyRatios(const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--voltage-rule", "--prioritize-ccd0", "--maxout"
    };
    const std::vector<std::string> keys = {
        "--capture", "--action", "--family",
        "--p-ratios", "--p-counts", "--e-ratios", "--e-counts",
        "--ccd1-p-ratios", "--ccd1-e-ratios",
        "--synch-p", "--synch-e", "--ring", "--core-ratios",
        "--top-modules", "--setting-index", "--setting-value", "--memss-ratio",
        "--cores", "--logical-cores", "--p-cores", "--e-cores", "--ccds",
        "--fused-ratios", "--fused-vids", "--mchbar", "--max-polls", "--mode"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ratios")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("apply-ratios")}});
    }
    R84S04aMode mode = R84S04aMode::SafeHardwareWrite;
    if (!parseS04aModeOpt(opts, mode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ratios")}});
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureDecode("apply-ratios", opts.getString("--capture"), out);
    }

    R8CoreTopology topo;
    if (!buildTopologyFromOpts(opts, topo, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ratios")}});
    }
    std::uint64_t mchbar = 0xfed10000ULL;
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    if (!opts.getHex64("--mchbar", mchbar, err, ~static_cast<std::uint64_t>(0), false, 0xfed10000ULL) ||
        !opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls) ||
        maxPolls == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              err.empty() ? "--max-polls must be >= 1" : err,
                              {{"subcommand", quote("apply-ratios")}});
    }

    const std::string family = opts.getString("--family", "ctl6");
    if (family != "ctl6" && family != "ctl5" && family != "ctl3" && family != "ctl2") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Invalid --family (expected ctl6, ctl5, ctl3, or ctl2): " + family,
                              {{"subcommand", quote("apply-ratios")}});
    }

    std::string action = opts.getString("--action", "");
    if (action.empty()) {
        if (opts.hasValue("--synch-p")) action = "synch-p";
        else if (opts.hasValue("--synch-e")) action = "synch-e";
        else if (opts.hasValue("--ring")) action = "ring";
        else if (opts.hasValue("--core-ratios")) action = "specific-core";
        else if (opts.hasValue("--memss-ratio")) action = "memss";
        else if (opts.hasValue("--setting-index")) action = "setting";
        else if (opts.hasFlag("--maxout")) action = "maxout";
        else action = "trl";
    }

    std::array<std::uint8_t, 8> pRatios{{50u, 50u, 50u, 50u, 50u, 50u, 50u, 50u}};
    std::array<std::uint8_t, 8> pCounts{{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}};
    std::array<std::uint8_t, 8> eRatios{{40u, 40u, 40u, 40u, 40u, 40u, 40u, 40u}};
    std::array<std::uint8_t, 8> eCounts{{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}};
    std::array<std::uint8_t, 8> ccd1PRatios = pRatios;
    std::array<std::uint8_t, 8> ccd1ERatios = eRatios;
    std::vector<std::string> coreRatioTokens;
    std::uint64_t topModules = 1u;
    std::uint64_t settingIndex = 0u;

    if (action == "trl") {
        if (!opts.hasValue("--p-ratios") && !opts.hasValue("--e-ratios")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "TRL action requires --p-ratios and/or --e-ratios",
                                  {{"subcommand", quote("apply-ratios")}});
        }
        if (opts.hasValue("--p-ratios") &&
            !parseCsvUint8Fixed8(opts.getString("--p-ratios"), pRatios, 50u, "--p-ratios", err)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ratios")}});
        }
        if (opts.hasValue("--p-counts") &&
            !parseCsvUint8Fixed8(opts.getString("--p-counts"), pCounts, 8u, "--p-counts", err)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ratios")}});
        }
        if (opts.hasValue("--e-ratios") &&
            !parseCsvUint8Fixed8(opts.getString("--e-ratios"), eRatios, 40u, "--e-ratios", err)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ratios")}});
        }
        if (opts.hasValue("--e-counts") &&
            !parseCsvUint8Fixed8(opts.getString("--e-counts"), eCounts, 8u, "--e-counts", err)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ratios")}});
        }
        ccd1PRatios = pRatios;
        ccd1ERatios = eRatios;
        if (opts.hasValue("--ccd1-p-ratios") &&
            !parseCsvUint8Fixed8(opts.getString("--ccd1-p-ratios"), ccd1PRatios, 50u, "--ccd1-p-ratios", err)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ratios")}});
        }
        if (opts.hasValue("--ccd1-e-ratios") &&
            !parseCsvUint8Fixed8(opts.getString("--ccd1-e-ratios"), ccd1ERatios, 40u, "--ccd1-e-ratios", err)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ratios")}});
        }
    } else if (action == "synch-p") {
        if (!opts.hasValue("--synch-p")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --synch-p",
                                  {{"subcommand", quote("apply-ratios")}});
        }
    } else if (action == "synch-e") {
        if (!opts.hasValue("--synch-e")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --synch-e",
                                  {{"subcommand", quote("apply-ratios")}});
        }
    } else if (action == "ring") {
        if (!opts.hasValue("--ring")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --ring",
                                  {{"subcommand", quote("apply-ratios")}});
        }
    } else if (action == "specific-core") {
        if (!opts.hasValue("--core-ratios")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --core-ratios",
                                  {{"subcommand", quote("apply-ratios")}});
        }
        coreRatioTokens = splitCsvTokens(opts.getString("--core-ratios"));
        if (coreRatioTokens.empty()) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Empty --core-ratios list",
                                  {{"subcommand", quote("apply-ratios")}});
        }
        for (std::size_t i = 0; i < coreRatioTokens.size(); ++i) {
            if (coreRatioTokens[i].empty()) continue;
            const GranularSuffixParseResult p = parseIntelCtl6RatioInput(coreRatioTokens[i], mode);
            if (p.error != 0) {
                return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                      "Invalid ratio token in --core-ratios: " + coreRatioTokens[i],
                                      {{"subcommand", quote("apply-ratios")}});
            }
        }
    } else if (action == "add-bin-p" || action == "add-bin-e") {
        if (!opts.getUInt64("--top-modules", topModules, err, 128u, false, 1u) || topModules == 0u) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  err.empty() ? "--top-modules must be >= 1" : err,
                                  {{"subcommand", quote("apply-ratios")}});
        }
    } else if (action == "maxout") {
        // no extra params needed
    } else if (action == "setting") {
        const std::size_t maxIdx = (family == "ctl5")
            ? (intelCtl5Domain2Catalog().size() - 1u)
            : (intelCtl6Domain2Catalog().size() - 1u);
        if (!opts.getUInt64("--setting-index", settingIndex, err, maxIdx, true, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ratios")}});
        }
        if (!opts.hasValue("--setting-value")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --setting-value",
                                  {{"subcommand", quote("apply-ratios")}});
        }
    } else if (action == "memss") {
        if (!opts.hasValue("--memss-ratio")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --memss-ratio",
                                  {{"subcommand", quote("apply-ratios")}});
        }
    } else {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unknown --action for apply-ratios: " + action,
                              {{"subcommand", quote("apply-ratios")}});
    }

    const int gateRc = r9RequireApplyFlag(opts, "r9-intel-ctl apply-ratios", err);
    if (gateRc != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, gateRc, err, {
            {"subcommand", quote("apply-ratios")},
            {"action", quote(action)},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int rc = acqRc != 0 ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              err.empty() ? r9ErrnoMessage(rc) : err,
                              {{"subcommand", quote("apply-ratios")},
                               {"action", quote(action)},
                               {"hardware_accessed", boolean(false)},
                               {"applied", boolean(false)}});
    }

    const int hostRc = guardIntelLiveHost(bundle, out, "apply-ratios", {
        {"action", quote(action)},
        {"applied", boolean(false)}
    });
    if (hostRc != 0) return hostRc;

    IntelCtl6Controller ctl6(topo, mchbar, false, static_cast<unsigned>(maxPolls));
    IntelCtl6Deps deps;
    deps.bus = bundle.lowLevel.get();
    S04aStatus st;

    if (action == "trl") {
        st = ctl6.onApplyRatioLimits(deps, pRatios, pCounts, eRatios, eCounts, ccd1PRatios, ccd1ERatios);
    } else if (action == "synch-p") {
        st = ctl6.onSynchAllP(deps, opts.getString("--synch-p"), mode);
    } else if (action == "synch-e") {
        st = ctl6.onSynchAllE(deps, opts.getString("--synch-e"), mode);
    } else if (action == "ring") {
        if (family == "ctl2") {
            IntelCtl2Controller ctl2(topo, false, false, false, static_cast<unsigned>(maxPolls));
            st = ctl2.onApplyRing(*bundle.lowLevel, nullptr, false, 1200u, opts.getString("--ring"));
        } else {
            st = ctl6.onApplyRing(deps, opts.getString("--ring"), mode);
        }
    } else if (action == "specific-core") {
        auto &rows = ctl6.coreWidget().rows();
        for (std::size_t i = 0; i < rows.size() && i < coreRatioTokens.size(); ++i) {
            rows[i].ratioText = coreRatioTokens[i];
        }
        st = ctl6.onApplySpecificCores(deps,
                                       opts.hasFlag("--voltage-rule"),
                                       opts.hasFlag("--prioritize-ccd0"),
                                       mode);
    } else if (action == "add-bin-p" || action == "add-bin-e") {
        st = ctl6.onAddBinModules(deps, action == "add-bin-e", static_cast<unsigned>(topModules), mode);
    } else if (action == "maxout") {
        st = ctl6.onMaxoutAllLimits(deps);
    } else if (action == "setting") {
        if (family == "ctl5") {
            IntelCtl5Controller ctl5(topo, mchbar, static_cast<unsigned>(maxPolls));
            st = ctl5.onWriteSetting(*bundle.lowLevel, static_cast<unsigned>(settingIndex),
                                     opts.getString("--setting-value"), mode);
        } else {
            st = ctl6.onWriteSetting(deps, static_cast<unsigned>(settingIndex),
                                     opts.getString("--setting-value"));
        }
    } else if (action == "memss") {
        IntelCtl3Controller ctl3(topo, mchbar, static_cast<unsigned>(maxPolls));
        st = ctl3.onApplyMemss(*bundle.lowLevel, opts.getString("--memss-ratio"), mode);
    }

    const Fields data = {
        {"subcommand", quote("apply-ratios")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"action", quote(action)},
        {"family", quote(family)},
        {"applied", boolean(st.error == 0)},
        {"dialog_title", quote(st.dialogTitle)},
        {"dialog_body", quote(st.dialogBody)},
        {"quirks", array(quoteStringVec(st.quirksTriggered))},
        {"ops_log", array(quoteStringVec(st.opsLog))}
    };
    if (st.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, st.error,
                              st.dialogBody.empty() ? r9ErrnoMessage(st.error) : st.dialogBody, data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 6. apply-fabric (--apply REQUIRED)
// ---------------------------------------------------------------------------
int handleApplyFabric(const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--ccd0-min", "--ccd0-max", "--ccd1-min", "--ccd1-max",
        "--freq-mhz", "--cores", "--ccds", "--max-polls", "--mode"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-fabric")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("apply-fabric")}});
    }
    R84S04aMode mode = R84S04aMode::SafeHardwareWrite;
    if (!parseS04aModeOpt(opts, mode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-fabric")}});
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureDecode("apply-fabric", opts.getString("--capture"), out);
    }

    R8CoreTopology topo;
    if (!buildTopologyFromOpts(opts, topo, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-fabric")}});
    }

    std::uint64_t ccd0Min = 0u, ccd0Max = 0u, ccd1Min = 0u, ccd1Max = 0u;
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    double freqMhz = 0.0;
    if (!opts.getUInt64("--ccd0-min", ccd0Min, err, 255u, true, 0u) ||
        !opts.getUInt64("--ccd0-max", ccd0Max, err, 255u, true, 0u) ||
        !opts.getUInt64("--ccd1-min", ccd1Min, err, 255u, false, ccd0Min) ||
        !opts.getUInt64("--ccd1-max", ccd1Max, err, 255u, false, ccd0Max) ||
        !opts.getDouble("--freq-mhz", freqMhz, err, 100.0, 10000.0, true, 0.0) ||
        !opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-fabric")}});
    }
    if (maxPolls == 0u || ccd0Min > ccd0Max || (topo.ccdCount > 1u && ccd1Min > ccd1Max)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Invalid fabric min/max ratio bounds or poll limit",
                              {{"subcommand", quote("apply-fabric")}});
    }

    const int gateRc = r9RequireApplyFlag(opts, "r9-intel-ctl apply-fabric", err);
    if (gateRc != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, gateRc, err, {
            {"subcommand", quote("apply-fabric")},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int rc = acqRc != 0 ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              err.empty() ? r9ErrnoMessage(rc) : err,
                              {{"subcommand", quote("apply-fabric")},
                               {"hardware_accessed", boolean(false)},
                               {"applied", boolean(false)}});
    }

    const int hostRc = guardIntelLiveHost(bundle, out, "apply-fabric", {
        {"applied", boolean(false)}
    });
    if (hostRc != 0) return hostRc;

    IntelCtl6Controller ctl(topo, 0xfed10000ULL, false, static_cast<unsigned>(maxPolls));
    IntelCtl6Deps deps;
    deps.bus = bundle.lowLevel.get();
    const S04aStatus st = ctl.onApplyFabric(deps,
                                            static_cast<unsigned>(ccd0Min),
                                            static_cast<unsigned>(ccd0Max),
                                            static_cast<unsigned>(ccd1Min),
                                            static_cast<unsigned>(ccd1Max),
                                            freqMhz, mode);

    const Fields data = {
        {"subcommand", quote("apply-fabric")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"ccd0_min", number(static_cast<double>(ccd0Min))},
        {"ccd0_max", number(static_cast<double>(ccd0Max))},
        {"ccd1_min", number(static_cast<double>(ccd1Min))},
        {"ccd1_max", number(static_cast<double>(ccd1Max))},
        {"fabric_freq_mhz", number(freqMhz)},
        {"applied", boolean(st.error == 0)},
        {"dialog_title", quote(st.dialogTitle)},
        {"dialog_body", quote(st.dialogBody)},
        {"quirks", array(quoteStringVec(st.quirksTriggered))},
        {"ops_log", array(quoteStringVec(st.opsLog))}
    };
    if (st.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, st.error,
                              st.dialogBody.empty() ? r9ErrnoMessage(st.error) : st.dialogBody, data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 7. apply-npu (--apply REQUIRED)
// ---------------------------------------------------------------------------
int handleApplyNpu(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--ratio", "--cpu", "--pci-toggle",
        "--vendor", "--device", "--max-polls", "--mode"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-npu")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("apply-npu")}});
    }
    R84S04aMode mode = R84S04aMode::SafeHardwareWrite;
    if (!parseS04aModeOpt(opts, mode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-npu")}});
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureDecode("apply-npu", opts.getString("--capture"), out);
    }

    if (!opts.hasValue("--ratio")) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --ratio",
                              {{"subcommand", quote("apply-npu")}});
    }
    const std::string ratioText = opts.getString("--ratio");
    if (mode == R84S04aMode::SafeHardwareWrite) {
        std::uint64_t rCheck = 0u;
        if (!R9CliOptions::parseUInt64(ratioText, rCheck, 255u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Invalid --ratio (expected 0..255): " + ratioText,
                                  {{"subcommand", quote("apply-npu")}});
        }
    }

    const std::string pciToggle = opts.getString("--pci-toggle", "auto");
    if (pciToggle != "auto" && pciToggle != "required" && pciToggle != "skip") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Invalid --pci-toggle (expected auto, required, or skip): " + pciToggle,
                              {{"subcommand", quote("apply-npu")}});
    }

    std::uint64_t cpuIdx = 0u;
    std::uint64_t vendorId = 0x8086u;
    std::uint64_t deviceId = 0xd71du;
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    if (!opts.getUInt64("--cpu", cpuIdx, err, 1024u, false, 0u) ||
        !opts.getHex64("--vendor", vendorId, err, 0xffffu, false, 0x8086u) ||
        !opts.getHex64("--device", deviceId, err, 0xffffu, false, 0xd71du) ||
        !opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls) ||
        maxPolls == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              err.empty() ? "--max-polls must be >= 1" : err,
                              {{"subcommand", quote("apply-npu")}});
    }

    const int gateRc = r9RequireApplyFlag(opts, "r9-intel-ctl apply-npu", err);
    if (gateRc != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, gateRc, err, {
            {"subcommand", quote("apply-npu")},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int rc = acqRc != 0 ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              err.empty() ? r9ErrnoMessage(rc) : err,
                              {{"subcommand", quote("apply-npu")},
                               {"hardware_accessed", boolean(false)},
                               {"applied", boolean(false)}});
    }

    const int hostRc = guardIntelLiveHost(bundle, out, "apply-npu", {
        {"applied", boolean(false)}
    });
    if (hostRc != 0) return hostRc;

    bool useRouteSysfs = false;
    bool pciDeviceFound = false;
    if (pciToggle == "required") {
        if (!bundle.pciSysfs) {
            return r9EmitEnvelope(out, kCmdName, 3, -ENODEV,
                                  "PCI sysfs transport unavailable for --pci-toggle required",
                                  {{"subcommand", quote("apply-npu")},
                                   {"hardware_accessed", boolean(true)},
                                   {"applied", boolean(false)},
                                   {"pci_toggle_mode", quote(pciToggle)}});
        }
        useRouteSysfs = true;
    } else if (pciToggle == "auto" && bundle.pciSysfs) {
        std::vector<MockPciSysfsDevice> devs;
        if (bundle.pciSysfs->listPciDevices(devs) == 0) {
            for (std::size_t i = 0; i < devs.size(); ++i) {
                if (!devs[i].readable) continue;
                if (matchPciSysfsIds(devs[i].vendorText, devs[i].deviceText,
                                     static_cast<std::uint16_t>(vendorId),
                                     static_cast<std::uint16_t>(deviceId),
                                     mode)) {
                    pciDeviceFound = true;
                    useRouteSysfs = true;
                    break;
                }
            }
        }
    }

    if (useRouteSysfs) {
        NpuApplyConfig cfg;
        cfg.cpu = static_cast<unsigned>(cpuIdx);
        cfg.npuVendor = static_cast<std::uint16_t>(vendorId);
        cfg.npuDevice = static_cast<std::uint16_t>(deviceId);
        cfg.maxGetBusyPolls = static_cast<unsigned>(maxPolls);
        cfg.maxSetBusyPolls = static_cast<unsigned>(maxPolls);
        cfg.pollDelayUs = 0u;
        cfg.requireApplyConfirmation = true;
        cfg.applyConfirmed = true;

        const NpuApplyResult r = executeNpuRatioApply(ratioText, *bundle.lowLevel, *bundle.pciSysfs, cfg);
        std::vector<std::string> writeRecs;
        writeRecs.reserve(r.sysfsWrites.size());
        for (std::size_t i = 0; i < r.sysfsWrites.size(); ++i) {
            writeRecs.push_back(object({
                {"path", quote(r.sysfsWrites[i].path)},
                {"value", quote(r.sysfsWrites[i].value)},
                {"error", number(static_cast<double>(r.sysfsWrites[i].error))}
            }));
        }

        const Fields data = {
            {"subcommand", quote("apply-npu")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"path", quote("r8_route_npu_sysfs")},
            {"pci_toggle_mode", quote(pciToggle)},
            {"pci_device_found", boolean(pciDeviceFound || r.applied || r.unbindPerformed)},
            {"applied", boolean(r.applied)},
            {"requested_ratio", number(static_cast<double>(r.requestedRatio))},
            {"unbind_performed", boolean(r.unbindPerformed)},
            {"msr_get_done", boolean(r.msrGetDone)},
            {"msr_set_done", boolean(r.msrSetDone)},
            {"rebind_attempted", boolean(r.rebindAttempted)},
            {"rebind_succeeded", boolean(r.rebindSucceeded)},
            {"rollback_error", number(static_cast<double>(r.rollbackError))},
            {"get_readback_low", quote(r9HexString(r.getReadbackLow, 4u))},
            {"set_payload_low", quote(r9HexString(r.setPayloadLow, 4u))},
            {"set_mailbox_cmd_high", quote(r9HexString(r.setMailboxCmdHigh, 4u))},
            {"get_polls", number(static_cast<double>(r.getPolls))},
            {"set_polls", number(static_cast<double>(r.setPolls))},
            {"dialog_title", quote(r.feedbackTitle)},
            {"dialog_body", quote(r.feedbackMessage)},
            {"sysfs_writes", array(writeRecs)}
        };
        if (r.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, r.error,
                                  r.feedbackMessage.empty() ? r9ErrnoMessage(r.error) : r.feedbackMessage,
                                  data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    R8CoreTopology topo;
    IntelCtl6Controller ctl(topo, 0xfed10000ULL, false, static_cast<unsigned>(maxPolls));
    IntelCtl6Deps deps;
    deps.bus = bundle.lowLevel.get();
    deps.pciSysfs = nullptr;
    const S04aStatus st = ctl.onApplyNpu(deps, ratioText, mode);

    const Fields data = {
        {"subcommand", quote("apply-npu")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"path", quote("intel_ctl6_ocmb")},
        {"pci_toggle_mode", quote(pciToggle)},
        {"pci_device_found", boolean(false)},
        {"requested_ratio", quote(ratioText)},
        {"set_mailbox_cmd_high", quote("0x80000811")},
        {"applied", boolean(st.error == 0)},
        {"dialog_title", quote(st.dialogTitle)},
        {"dialog_body", quote(st.dialogBody)},
        {"quirks", array(quoteStringVec(st.quirksTriggered))},
        {"ops_log", array(quoteStringVec(st.opsLog))}
    };
    if (st.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, st.error,
                              st.dialogBody.empty() ? r9ErrnoMessage(st.error) : st.dialogBody, data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 8. apply-ngu (--apply REQUIRED)
// ---------------------------------------------------------------------------
int handleApplyNgu(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--ratio", "--family", "--mchbar", "--max-polls", "--mode"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ngu")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("apply-ngu")}});
    }
    R84S04aMode mode = R84S04aMode::SafeHardwareWrite;
    if (!parseS04aModeOpt(opts, mode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-ngu")}});
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureDecode("apply-ngu", opts.getString("--capture"), out);
    }

    const std::string family = opts.getString("--family", "nvl");
    if (family != "nvl" && family != "arl") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Invalid --family (expected nvl or arl): " + family,
                              {{"subcommand", quote("apply-ngu")}});
    }
    std::int64_t ratioVal = 0;
    std::uint64_t mchbar = 0xfed10000ULL;
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    if (!opts.getInt64("--ratio", ratioVal, err, -1000, 1000, true, 0) ||
        !opts.getHex64("--mchbar", mchbar, err, ~static_cast<std::uint64_t>(0), false, 0xfed10000ULL) ||
        !opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls) ||
        maxPolls == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              err.empty() ? "--max-polls must be >= 1" : err,
                              {{"subcommand", quote("apply-ngu")}});
    }

    const int gateRc = r9RequireApplyFlag(opts, "r9-intel-ctl apply-ngu", err);
    if (gateRc != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, gateRc, err, {
            {"subcommand", quote("apply-ngu")},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int rc = acqRc != 0 ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              err.empty() ? r9ErrnoMessage(rc) : err,
                              {{"subcommand", quote("apply-ngu")},
                               {"hardware_accessed", boolean(false)},
                               {"applied", boolean(false)}});
    }

    const int hostRc = guardIntelLiveHost(bundle, out, "apply-ngu", {
        {"applied", boolean(false)}
    });
    if (hostRc != 0) return hostRc;

    const SetNguResult r = setNguRatio(*bundle.lowLevel, family == "nvl", mchbar,
                                       static_cast<int>(ratioVal), mode,
                                       static_cast<unsigned>(maxPolls));
    std::vector<std::string> mmioAddrs;
    mmioAddrs.reserve(r.mmioWriteAddresses.size());
    for (std::size_t i = 0; i < r.mmioWriteAddresses.size(); ++i) {
        mmioAddrs.push_back(quote(r9HexString(r.mmioWriteAddresses[i], 8u)));
    }

    const Fields data = {
        {"subcommand", quote("apply-ngu")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"family", quote(family)},
        {"mchbar", quote(r9HexString(mchbar, 8u))},
        {"requested_ratio", number(static_cast<double>(r.requestedRatio))},
        {"effective_ratio", number(static_cast<double>(r.effectiveRatio))},
        {"clamped_low", boolean(r.clampedLow)},
        {"clamped_high", boolean(r.clampedHigh)},
        {"q10_negative_wrap_witnessed", boolean(r.q10NegativeWrapWitnessed)},
        {"q10_base_omission_witnessed", boolean(r.q10BaseOmissionWitnessed)},
        {"mmio_write_addresses", array(mmioAddrs)},
        {"applied", boolean(r.error == 0)}
    };
    if (r.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, r.error,
                              "setNguRatio failed: " + r9ErrnoMessage(r.error), data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 9. apply-gt (--apply REQUIRED)
// ---------------------------------------------------------------------------
int handleApplyGt(const std::vector<std::string> &args,
                  std::ostream &out,
                  const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {"--capture", "--ratio", "--max-polls", "--mode"};
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-gt")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("apply-gt")}});
    }
    R84S04aMode mode = R84S04aMode::SafeHardwareWrite;
    if (!parseS04aModeOpt(opts, mode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("apply-gt")}});
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureDecode("apply-gt", opts.getString("--capture"), out);
    }

    if (!opts.hasValue("--ratio")) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --ratio",
                              {{"subcommand", quote("apply-gt")}});
    }
    const std::string ratioText = opts.getString("--ratio");
    if (mode == R84S04aMode::SafeHardwareWrite) {
        std::uint64_t rCheck = 0u;
        if (!R9CliOptions::parseUInt64(ratioText, rCheck, 255u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "Invalid --ratio (expected 0..255): " + ratioText,
                                  {{"subcommand", quote("apply-gt")}});
        }
    }
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    if (!opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls) || maxPolls == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              err.empty() ? "--max-polls must be >= 1" : err,
                              {{"subcommand", quote("apply-gt")}});
    }

    const int gateRc = r9RequireApplyFlag(opts, "r9-intel-ctl apply-gt", err);
    if (gateRc != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, gateRc, err, {
            {"subcommand", quote("apply-gt")},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int rc = acqRc != 0 ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              err.empty() ? r9ErrnoMessage(rc) : err,
                              {{"subcommand", quote("apply-gt")},
                               {"hardware_accessed", boolean(false)},
                               {"applied", boolean(false)}});
    }

    const int hostRc = guardIntelLiveHost(bundle, out, "apply-gt", {
        {"applied", boolean(false)}
    });
    if (hostRc != 0) return hostRc;

    R8CoreTopology topo;
    IntelCtl6Controller ctl(topo, 0xfed10000ULL, false, static_cast<unsigned>(maxPolls));
    IntelCtl6Deps deps;
    deps.bus = bundle.lowLevel.get();
    const S04aStatus st = ctl.onApplyGt(deps, ratioText, mode);

    const Fields data = {
        {"subcommand", quote("apply-gt")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"ratio", quote(ratioText)},
        {"applied", boolean(st.error == 0)},
        {"dialog_title", quote(st.dialogTitle)},
        {"dialog_body", quote(st.dialogBody)},
        {"ops_log", array(quoteStringVec(st.opsLog))}
    };
    if (st.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, st.error,
                              st.dialogBody.empty() ? r9ErrnoMessage(st.error) : st.dialogBody, data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 10. water-preset (--apply REQUIRED)
// ---------------------------------------------------------------------------
int handleWaterPreset(const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--family", "--cpu-brand",
        "--cores", "--logical-cores", "--sp", "--fused-ratios", "--max-polls", "--mode"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("water-preset")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("water-preset")}});
    }
    R84S04aMode mode = R84S04aMode::SafeHardwareWrite;
    if (!parseS04aModeOpt(opts, mode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("water-preset")}});
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureDecode("water-preset", opts.getString("--capture"), out);
    }

    const std::string family = opts.getString("--family", "ctl6");
    if (family != "ctl6" && family != "ctl5") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Invalid --family (expected ctl6 or ctl5): " + family,
                              {{"subcommand", quote("water-preset")}});
    }
    R8CoreTopology topo;
    if (!buildTopologyFromOpts(opts, topo, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("water-preset")}});
    }
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    if (!opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls) || maxPolls == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              err.empty() ? "--max-polls must be >= 1" : err,
                              {{"subcommand", quote("water-preset")}});
    }

    const int gateRc = r9RequireApplyFlag(opts, "r9-intel-ctl water-preset", err);
    if (gateRc != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, gateRc, err, {
            {"subcommand", quote("water-preset")},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)}
        });
    }

    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int rc = acqRc != 0 ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              err.empty() ? r9ErrnoMessage(rc) : err,
                              {{"subcommand", quote("water-preset")},
                               {"hardware_accessed", boolean(false)},
                               {"applied", boolean(false)}});
    }

    const int hostRc = guardIntelLiveHost(bundle, out, "water-preset", {
        {"applied", boolean(false)}
    });
    if (hostRc != 0) return hostRc;

    std::string brand = opts.getString("--cpu-brand", "");
    if (brand.empty()) {
        brand = readCpuidBrandString(*bundle.lowLevel);
    }
    StaticPlatformEnv env("", brand);

    IntelCtl6WaterPresetResult res;
    if (family == "ctl5") {
        IntelCtl5Controller ctl5(topo, 0xfed10000ULL, static_cast<unsigned>(maxPolls));
        res = ctl5.onWaterPreset(*bundle.lowLevel, env);
    } else {
        IntelCtl6Controller ctl6(topo, 0xfed10000ULL, false, static_cast<unsigned>(maxPolls));
        IntelCtl6Deps deps;
        deps.bus = bundle.lowLevel.get();
        deps.env = &env;
        res = ctl6.onWaterPreset(deps, mode);
    }

    const Fields data = {
        {"subcommand", quote("water-preset")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"family", quote(family)},
        {"cpu_brand", quote(brand)},
        {"base_sp", number(static_cast<double>(res.baseSp))},
        {"delta_sp_mhz", number(res.deltaSpMhz)},
        {"target_2core_mhz", number(res.target2CoreMhz)},
        {"target_4core_mhz", number(res.target4CoreMhz)},
        {"target_allcore_mhz", number(res.targetAllCoreMhz)},
        {"voltage_2core_mv", number(res.voltage2CoreMv)},
        {"voltage_4core_mv", number(res.voltage4CoreMv)},
        {"voltage_allcore_mv", number(res.voltageAllCoreMv)},
        {"pl1_pl2_watts", number(static_cast<double>(res.pl1Pl2Watts))},
        {"applied", boolean(res.error == 0)},
        {"dialog_title", quote(res.status.dialogTitle)},
        {"dialog_body", quote(res.status.dialogBody)}
    };
    if (res.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, res.error,
                              "Water preset failed: " + r9ErrnoMessage(res.error), data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 11. profile-save (Offline or --live snapshot)
// ---------------------------------------------------------------------------
int handleProfileSave(const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--live"};
    const std::vector<std::string> keys = {
        "--file", "--format", "--cores",
        "--cpu-bclk", "--soc-bclk", "--pcie-bclk",
        "--ngu-ratio", "--gt-ratio", "--memss-ratio", "--npu-ratio",
        "--p-ratios", "--e-ratios", "--per-core-ratios",
        "--ufs-ccd0-min", "--ufs-ccd0-max", "--ufs-ccd1-min", "--ufs-ccd1-max"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("profile-save")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("profile-save")}});
    }

    if (!opts.hasValue("--file")) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --file",
                              {{"subcommand", quote("profile-save")}});
    }
    const std::string filePath = opts.getString("--file");
    const std::string fmt = opts.getString("--format", "ctl6");
    if (fmt != "ctl6" && fmt != "ctl5" && fmt != "ctl3" && fmt != "ctl2") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Invalid --format (expected ctl6, ctl5, ctl3, or ctl2): " + fmt,
                              {{"subcommand", quote("profile-save")}});
    }

    double cpuBclk = 100.0, socBclk = 100.0, pcieBclk = 100.0;
    std::uint64_t nguRatio = 0u, gtRatio = 0u, memssRatio = 0u, npuRatio = 0u;
    std::uint64_t ufs0Min = 0u, ufs0Max = 0u, ufs1Min = 0u, ufs1Max = 0u;
    std::uint64_t coreCount = 8u;
    if (!opts.getDouble("--cpu-bclk", cpuBclk, err, 50.0, 500.0, false, 100.0) ||
        !opts.getDouble("--soc-bclk", socBclk, err, 50.0, 500.0, false, 100.0) ||
        !opts.getDouble("--pcie-bclk", pcieBclk, err, 50.0, 500.0, false, 100.0) ||
        !opts.getUInt64("--ngu-ratio", nguRatio, err, 255u, false, 0u) ||
        !opts.getUInt64("--gt-ratio", gtRatio, err, 255u, false, 0u) ||
        !opts.getUInt64("--memss-ratio", memssRatio, err, 255u, false, 0u) ||
        !opts.getUInt64("--npu-ratio", npuRatio, err, 255u, false, 0u) ||
        !opts.getUInt64("--ufs-ccd0-min", ufs0Min, err, 255u, false, 0u) ||
        !opts.getUInt64("--ufs-ccd0-max", ufs0Max, err, 255u, false, 0u) ||
        !opts.getUInt64("--ufs-ccd1-min", ufs1Min, err, 255u, false, 0u) ||
        !opts.getUInt64("--ufs-ccd1-max", ufs1Max, err, 255u, false, 0u) ||
        !opts.getUInt64("--cores", coreCount, err, kMaxProfileCores, false, 8u) ||
        coreCount == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              err.empty() ? "--cores must be >= 1" : err,
                              {{"subcommand", quote("profile-save")}});
    }

    std::array<std::uint8_t, 8> pTrl{{50u, 50u, 50u, 50u, 50u, 50u, 50u, 50u}};
    std::array<std::uint8_t, 8> eTrl{{40u, 40u, 40u, 40u, 40u, 40u, 40u, 40u}};
    std::vector<int> perCoreRatios;
    if (opts.hasValue("--p-ratios") &&
        !parseCsvUint8Fixed8(opts.getString("--p-ratios"), pTrl, 50u, "--p-ratios", err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("profile-save")}});
    }
    if (opts.hasValue("--e-ratios") &&
        !parseCsvUint8Fixed8(opts.getString("--e-ratios"), eTrl, 40u, "--e-ratios", err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("profile-save")}});
    }
    if (opts.hasValue("--per-core-ratios") &&
        !parseCsvInts(opts.getString("--per-core-ratios"), perCoreRatios, 0, 255, "--per-core-ratios", err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("profile-save")}});
    }

    bool hardwareAccessed = false;
    if (opts.hasFlag("--live")) {
        R9CliLazyHardware hw(factory);
        R9LiveTransportBundle bundle;
        const int acqRc = hw.acquire(bundle, &err);
        if (acqRc != 0 || !bundle.hasLowLevel()) {
            const int rc = acqRc != 0 ? acqRc : -ENODEV;
            return r9EmitEnvelope(out, kCmdName, 3, rc,
                                  err.empty() ? r9ErrnoMessage(rc) : err,
                                  {{"subcommand", quote("profile-save")},
                                   {"offline", boolean(false)},
                                   {"hardware_accessed", boolean(false)}});
        }
        const int hostRc = guardIntelLiveHost(bundle, out, "profile-save", {
            {"file", quote(filePath)},
            {"format", quote(fmt)}
        });
        if (hostRc != 0) return hostRc;
        hardwareAccessed = true;
        std::uint64_t msr1ad = 0u, msr650 = 0u, msr620 = 0u;
        if (!opts.hasValue("--p-ratios") && bundle.lowLevel->msrRead(0u, 0x1adu, msr1ad) == 0) {
            for (std::size_t i = 0; i < 8u; ++i) {
                pTrl[i] = static_cast<std::uint8_t>((msr1ad >> (i * 8u)) & 0xffu);
            }
        }
        if (!opts.hasValue("--e-ratios") && bundle.lowLevel->msrRead(0u, 0x650u, msr650) == 0) {
            for (std::size_t i = 0; i < 8u; ++i) {
                eTrl[i] = static_cast<std::uint8_t>((msr650 >> (i * 8u)) & 0xffu);
            }
        }
        if (!opts.hasValue("--ufs-ccd0-min") && !opts.hasValue("--ufs-ccd0-max") &&
            bundle.lowLevel->msrRead(0u, 0x620u, msr620) == 0) {
            ufs0Max = msr620 & 0x7fu;
            ufs0Min = (msr620 >> 8) & 0x7fu;
        }
    }

    FileProfileStore store;
    R8CoreTopology topo;
    topo.physicalCores = static_cast<unsigned>(coreCount);
    S04aStatus st;
    std::size_t bytesWritten = 0u;
    std::size_t expectedBytes = 0u;

    if (fmt == "ctl6") {
        IntelCtl6BinaryProfile prof;
        prof.cpuBclkMhz = static_cast<float>(cpuBclk);
        prof.socBclkMhz = static_cast<float>(socBclk);
        prof.pcieBclkMhz = static_cast<float>(pcieBclk);
        prof.nguRatio = static_cast<std::uint8_t>(nguRatio);
        prof.gtRatio = static_cast<std::uint8_t>(gtRatio);
        prof.memssRatio = static_cast<std::uint8_t>(memssRatio);
        prof.npuRatio = static_cast<std::uint8_t>(npuRatio);
        prof.ccd0PTrl = pTrl;
        prof.ccd0ETrl = eTrl;
        prof.ccd1PTrl = pTrl;
        prof.ccd1ETrl = eTrl;
        prof.ufsCcd0Min = static_cast<std::uint8_t>(ufs0Min);
        prof.ufsCcd0Max = static_cast<std::uint8_t>(ufs0Max);
        prof.ufsCcd1Min = static_cast<std::uint8_t>(ufs1Min);
        prof.ufsCcd1Max = static_cast<std::uint8_t>(ufs1Max);
        for (std::size_t i = 0; i < kMaxProfileCores && i < perCoreRatios.size(); ++i) {
            prof.perCoreRatios[i] = static_cast<std::uint8_t>(perCoreRatios[i]);
        }
        IntelCtl6Controller ctl(topo);
        IntelCtl6Deps deps;
        deps.profileStore = &store;
        st = ctl.onSaveProfile(deps, filePath, prof);
        bytesWritten = kIntelCtl6ProfileBytes;
        expectedBytes = kIntelCtl6ProfileBytes;
    } else if (fmt == "ctl5") {
        IntelCtl5BinaryProfile prof;
        prof.cpuBclkMhz = static_cast<float>(cpuBclk);
        prof.socBclkMhz = static_cast<float>(socBclk);
        prof.trlRatios = pTrl;
        prof.trlCounts = {{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}};
        prof.ufsCu0Min = static_cast<std::uint8_t>(ufs0Min);
        prof.ufsCu0Max = static_cast<std::uint8_t>(ufs0Max);
        prof.ufsCu1Min = static_cast<std::uint8_t>(ufs1Min);
        prof.ufsCu1Max = static_cast<std::uint8_t>(ufs1Max);
        for (std::size_t i = 0; i < kMaxProfileCores && i < perCoreRatios.size(); ++i) {
            prof.perCoreRatios[i] = static_cast<std::uint8_t>(perCoreRatios[i]);
        }
        IntelCtl5Controller ctl(topo);
        st = ctl.onSaveProfile(store, filePath, prof);
        bytesWritten = kIntelCtl5ProfileBytes;
        expectedBytes = kIntelCtl5ProfileBytes;
    } else if (fmt == "ctl3") {
        IntelCtl3CsvProfile prof;
        prof.base.bclkMhz = cpuBclk;
        prof.base.pcieMhz = pcieBclk;
        for (std::size_t i = 0; i < 8u; ++i) {
            prof.base.pCoreRatios[i] = static_cast<double>(pTrl[i]);
            prof.base.pCoreCounts[i] = static_cast<double>(i + 1u);
            prof.base.eCoreRatios[i] = static_cast<double>(eTrl[i]);
            prof.base.eCoreCounts[i] = static_cast<double>(i + 1u);
        }
        prof.base.cacheRatio620 = {{static_cast<double>(ufs0Max), static_cast<double>(ufs0Min)}};
        prof.base.octvb2Tuples.push_back(std::array<double, 5>{{0.0, 0.0, 0.0, 0.0, 0.0}});
        prof.subDomainRatios = {{
            0u, 0u,
            static_cast<std::uint8_t>(memssRatio),
            static_cast<std::uint8_t>(nguRatio),
            static_cast<std::uint8_t>(npuRatio)
        }};
        prof.octvbArl.perCore.push_back(OctvbPointPair(70, 0, 80, 0));
        prof.octvbArl.pCoreTrl.push_back(OctvbPointPair(70, 0, 80, 0));
        prof.octvbArl.eCoreTrl.push_back(OctvbPointPair(70, 0, 80, 0));
        for (std::size_t i = 0; i < perCoreRatios.size(); ++i) {
            prof.base.perCoreRatios.push_back(static_cast<double>(perCoreRatios[i]));
        }
        IntelCtl3Controller ctl(topo);
        st = ctl.onSaveProfile(store, filePath, prof);
        bytesWritten = serializeIntelCtl3CsvProfile(prof).size();
        expectedBytes = bytesWritten;
    } else {
        IntelCtl2CsvProfile prof;
        prof.bclkMhz = cpuBclk;
        prof.pcieMhz = pcieBclk;
        for (std::size_t i = 0; i < 8u; ++i) {
            prof.pCoreRatios[i] = static_cast<double>(pTrl[i]);
            prof.pCoreCounts[i] = static_cast<double>(i + 1u);
            prof.eCoreRatios[i] = static_cast<double>(eTrl[i]);
            prof.eCoreCounts[i] = static_cast<double>(i + 1u);
        }
        prof.cacheRatio620 = {{static_cast<double>(ufs0Max), static_cast<double>(ufs0Min)}};
        prof.octvb2Tuples.push_back(std::array<double, 5>{{0.0, 0.0, 0.0, 0.0, 0.0}});
        for (std::size_t i = 0; i < perCoreRatios.size(); ++i) {
            prof.perCoreRatios.push_back(static_cast<double>(perCoreRatios[i]));
        }
        IntelCtl2Controller ctl(topo);
        st = ctl.onSaveProfile(store, filePath, prof);
        bytesWritten = serializeIntelCtl2CsvProfile(prof).size();
        expectedBytes = bytesWritten;
    }

    const Fields data = {
        {"subcommand", quote("profile-save")},
        {"offline", boolean(!hardwareAccessed)},
        {"hardware_accessed", boolean(hardwareAccessed)},
        {"file", quote(filePath)},
        {"format", quote(fmt)},
        {"bytes_written", number(static_cast<double>(st.error == 0 ? bytesWritten : 0u))},
        {"expected_bytes", number(static_cast<double>(expectedBytes))},
        {"cpu_bclk_mhz", number(cpuBclk)},
        {"soc_bclk_mhz", number(socBclk)},
        {"pcie_bclk_mhz", number(pcieBclk)},
        {"ngu_ratio", number(static_cast<double>(nguRatio))},
        {"gt_ratio", number(static_cast<double>(gtRatio))},
        {"memss_ratio", number(static_cast<double>(memssRatio))},
        {"npu_ratio", number(static_cast<double>(npuRatio))},
        {"ops_log", array(quoteStringVec(st.opsLog))}
    };
    if (st.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, st.error,
                              "Failed to save profile: " + r9ErrnoMessage(st.error), data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 12. profile-load (Offline decode/Q18 check, OR Live apply with --apply)
// ---------------------------------------------------------------------------
int handleProfileLoad(const std::vector<std::string> &args,
                      std::ostream &out,
                      const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--live"};
    const std::vector<std::string> keys = {
        "--file", "--capture", "--format",
        "--cores", "--logical-cores", "--ccds", "--mchbar", "--max-polls", "--mode"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("profile-load")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("profile-load")}});
    }
    R84S04aMode mode = R84S04aMode::SafeHardwareWrite;
    if (!parseS04aModeOpt(opts, mode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("profile-load")}});
    }
    if (opts.hasValue("--capture") && !opts.hasValue("--file")) {
        return runOfflineCaptureDecode("profile-load", opts.getString("--capture"), out);
    }
    if (!opts.hasValue("--file")) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Missing required option: --file (or --capture)",
                              {{"subcommand", quote("profile-load")}});
    }

    const std::string filePath = opts.getString("--file");
    const std::string fmt = opts.getString("--format", "ctl6");
    if (fmt != "ctl6" && fmt != "ctl5" && fmt != "ctl3" && fmt != "ctl2") {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Invalid --format (expected ctl6, ctl5, ctl3, or ctl2): " + fmt,
                              {{"subcommand", quote("profile-load")}});
    }

    R8CoreTopology topo;
    if (!buildTopologyFromOpts(opts, topo, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("profile-load")}});
    }
    std::uint64_t mchbar = 0xfed10000ULL;
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    if (!opts.getHex64("--mchbar", mchbar, err, ~static_cast<std::uint64_t>(0), false, 0xfed10000ULL) ||
        !opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls) ||
        maxPolls == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              err.empty() ? "--max-polls must be >= 1" : err,
                              {{"subcommand", quote("profile-load")}});
    }

    if (opts.hasFlag("--live") && !opts.hasFlag("--apply")) {
        const int gateRc = r9RequireApplyFlag(opts, "r9-intel-ctl profile-load --live", err);
        return r9EmitEnvelope(out, kCmdName, 2, gateRc, err, {
            {"subcommand", quote("profile-load")},
            {"file", quote(filePath)},
            {"format", quote(fmt)},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)}
        });
    }

    // Always read and strictly validate profile BEFORE touching any hardware (Q18 guard!).
    std::vector<std::uint8_t> rawBytes;
    const int readRc = r9ReadCaptureFileBytes(filePath, rawBytes, err, kR9MaxCaptureFileBytes);
    if (readRc != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, readRc, err, {
            {"subcommand", quote("profile-load")},
            {"file", quote(filePath)},
            {"format", quote(fmt)},
            {"offline", boolean(!opts.hasFlag("--apply"))},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)}
        });
    }

    ProfileDecodeResult dec;
    dec.actualBytes = rawBytes.size();
    dec.expectedBytes = rawBytes.size();
    double cpuBclk = 0.0, socBclk = 0.0, pcieBclk = 0.0;
    unsigned nguRatio = 0u, gtRatio = 0u, memssRatio = 0u, npuRatio = 0u;
    IntelCtl6BinaryProfile prof6;
    IntelCtl5BinaryProfile prof5;
    IntelCtl3CsvProfile prof3;
    IntelCtl2CsvProfile prof2;

    if (fmt == "ctl6") {
        dec = deserializeIntelCtl6Profile(rawBytes, prof6, mode);
        if (dec.error == 0) {
            cpuBclk = static_cast<double>(prof6.cpuBclkMhz);
            socBclk = static_cast<double>(prof6.socBclkMhz);
            pcieBclk = static_cast<double>(prof6.pcieBclkMhz);
            nguRatio = prof6.nguRatio;
            gtRatio = prof6.gtRatio;
            memssRatio = prof6.memssRatio;
            npuRatio = prof6.npuRatio;
        }
    } else if (fmt == "ctl5") {
        dec = deserializeIntelCtl5Profile(rawBytes, prof5, mode);
        if (dec.error == 0) {
            cpuBclk = static_cast<double>(prof5.cpuBclkMhz);
            socBclk = static_cast<double>(prof5.socBclkMhz);
        }
    } else if (fmt == "ctl3") {
        const std::string csv(rawBytes.begin(), rawBytes.end());
        dec.error = parseIntelCtl3CsvProfile(csv, prof3);
        if (dec.error == 0) {
            cpuBclk = prof3.base.bclkMhz;
            pcieBclk = prof3.base.pcieMhz;
            memssRatio = prof3.subDomainRatios[2];
            nguRatio = prof3.subDomainRatios[3];
            npuRatio = prof3.subDomainRatios[4];
        } else {
            dec.dialogTitle = "Error";
            dec.dialogBody = "Invalid intel_ctl3 CSV profile";
        }
    } else {
        const std::string csv(rawBytes.begin(), rawBytes.end());
        dec.error = parseIntelCtl2CsvProfile(csv, prof2);
        if (dec.error == 0) {
            cpuBclk = prof2.bclkMhz;
            pcieBclk = prof2.pcieMhz;
        } else {
            dec.dialogTitle = "Error";
            dec.dialogBody = "Invalid intel_ctl2 CSV profile";
        }
    }

    if (dec.error != 0) {
        std::vector<std::string> quirks;
        if (dec.oversizedRejected || dec.wouldOverflowStack) quirks.push_back("Q18");
        const Fields failData = {
            {"subcommand", quote("profile-load")},
            {"file", quote(filePath)},
            {"format", quote(fmt)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)},
            {"actual_bytes", number(static_cast<double>(dec.actualBytes))},
            {"expected_bytes", number(static_cast<double>(dec.expectedBytes))},
            {"undersized_rejected", boolean(dec.undersizedRejected)},
            {"oversized_rejected", boolean(dec.oversizedRejected)},
            {"would_overflow_stack", boolean(dec.wouldOverflowStack)},
            {"dialog_title", quote(dec.dialogTitle)},
            {"dialog_body", quote(dec.dialogBody)},
            {"quirks", array(quoteStringVec(quirks))}
        };
        return r9EmitEnvelope(out, kCmdName, 3, dec.error,
                              dec.dialogBody.empty() ? r9ErrnoMessage(dec.error) : dec.dialogBody,
                              failData);
    }

    if (!opts.hasFlag("--apply")) {
        const Fields data = {
            {"subcommand", quote("profile-load")},
            {"file", quote(filePath)},
            {"format", quote(fmt)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)},
            {"valid", boolean(true)},
            {"actual_bytes", number(static_cast<double>(dec.actualBytes))},
            {"expected_bytes", number(static_cast<double>(dec.expectedBytes))},
            {"cpu_bclk_mhz", number(cpuBclk)},
            {"soc_bclk_mhz", number(socBclk)},
            {"pcie_bclk_mhz", number(pcieBclk)},
            {"ngu_ratio", number(static_cast<double>(nguRatio))},
            {"gt_ratio", number(static_cast<double>(gtRatio))},
            {"memss_ratio", number(static_cast<double>(memssRatio))},
            {"npu_ratio", number(static_cast<double>(npuRatio))}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    // Live apply path (--apply passed and profile validated cleanly)
    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int rc = acqRc != 0 ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              err.empty() ? r9ErrnoMessage(rc) : err,
                              {{"subcommand", quote("profile-load")},
                               {"file", quote(filePath)},
                               {"format", quote(fmt)},
                               {"offline", boolean(false)},
                               {"hardware_accessed", boolean(false)},
                               {"applied", boolean(false)}});
    }

    const int hostRc = guardIntelLiveHost(bundle, out, "profile-load", {
        {"file", quote(filePath)},
        {"format", quote(fmt)},
        {"applied", boolean(false)}
    });
    if (hostRc != 0) return hostRc;

    FileProfileStore store;
    S04aStatus st;
    if (fmt == "ctl6") {
        IntelCtl6Controller ctl(topo, mchbar, false, static_cast<unsigned>(maxPolls));
        IntelCtl6Deps deps;
        deps.bus = bundle.lowLevel.get();
        deps.profileStore = &store;
        st = ctl.onLoadProfile(deps, filePath, prof6, mode);
    } else if (fmt == "ctl5") {
        IntelCtl5Controller ctl(topo, mchbar, static_cast<unsigned>(maxPolls));
        st = ctl.onLoadProfile(*bundle.lowLevel, store, filePath, prof5, mode);
    } else if (fmt == "ctl3") {
        IntelCtl3Controller ctl(topo, mchbar, static_cast<unsigned>(maxPolls));
        st = ctl.onLoadProfile(*bundle.lowLevel, store, filePath, prof3, mode);
    } else {
        IntelCtl2Controller ctl(topo, false, false, false, static_cast<unsigned>(maxPolls));
        st = ctl.onLoadProfile(*bundle.lowLevel, store, filePath, prof2);
    }

    const Fields data = {
        {"subcommand", quote("profile-load")},
        {"file", quote(filePath)},
        {"format", quote(fmt)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(st.error == 0)},
        {"actual_bytes", number(static_cast<double>(dec.actualBytes))},
        {"expected_bytes", number(static_cast<double>(dec.expectedBytes))},
        {"cpu_bclk_mhz", number(cpuBclk)},
        {"soc_bclk_mhz", number(socBclk)},
        {"pcie_bclk_mhz", number(pcieBclk)},
        {"ngu_ratio", number(static_cast<double>(nguRatio))},
        {"gt_ratio", number(static_cast<double>(gtRatio))},
        {"memss_ratio", number(static_cast<double>(memssRatio))},
        {"npu_ratio", number(static_cast<double>(npuRatio))},
        {"dialog_title", quote(st.dialogTitle)},
        {"dialog_body", quote(st.dialogBody)},
        {"quirks", array(quoteStringVec(st.quirksTriggered))},
        {"ops_log", array(quoteStringVec(st.opsLog))}
    };
    if (st.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, st.error,
                              st.dialogBody.empty() ? r9ErrnoMessage(st.error) : st.dialogBody, data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

// ---------------------------------------------------------------------------
// 13. w790-w890-z790 (Intel W790 / W890 / Z790 Gaps -- Live & Offline)
// ---------------------------------------------------------------------------
int handleW790W890Z790(const std::vector<std::string> &args,
                       std::ostream &out,
                       const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--probe-b4", "--ddr4", "--arl"
    };
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode",
        "--rail", "--mv",
        "--vcore-in", "--fivra-in", "--faon-in", "--ehv-in",
        "--mc-vccd", "--mc-vccd0", "--mc-vccd1",
        "--pch-v082", "--pch-v105", "--vnn-main", "--cpu-3v3", "--pch-v18a",
        "--setting-index", "--value", "--aux-core",
        "--ordinal", "--channel-slot", "--sagv-count", "--target",
        "--cores", "--logical-cores", "--max-polls"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("w790-w890-z790")}});
    }
    if (!opts.positionals().empty()) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unexpected positional argument: " + opts.positionals().front(),
                              {{"subcommand", quote("w790-w890-z790")}});
    }
    R8IntelExecutionMode intelMode = R8IntelExecutionMode::SafeHardwareWrite;
    if (!parseIntelExecModeOpt(opts, intelMode, err)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err, {{"subcommand", quote("w790-w890-z790")}});
    }
    if (opts.hasValue("--capture")) {
        return runOfflineCaptureDecode("w790-w890-z790", opts.getString("--capture"), out);
    }

    const std::string op = opts.getString("--op", "catalog");
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    if (!opts.getUInt64("--max-polls", maxPolls, err, 100000u, false, kDefaultOcmbMaxPolls) || maxPolls == 0u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              err.empty() ? "--max-polls must be >= 1" : err,
                              {{"subcommand", quote("w790-w890-z790")}});
    }

    // --- Pure offline sub-operations (zero hardware access) ---
    if (op == "catalog") {
        const auto &cat = r8IntelPartialCatalog();
        std::size_t w790Count = 0u, w890Count = 0u, z790Count = 0u;
        for (std::size_t i = 0; i < cat.size(); ++i) {
            const std::string p(cat[i].platform);
            if (p == "w790") ++w790Count;
            else if (p == "w890") ++w890Count;
            else if (p == "z790") ++z790Count;
        }
        const Z790AdlTimingsDeadNamesProof deadProof = z790AdlTimingsDeadNamesProof();
        const Z790AdlTimingsWindowsBoundary winBound = z790AdlTimingsWindowsBoundary();
        const auto &w890Specs = w890EcRailSpecs();
        const auto &z790Domain2 = z790IntelCtlDomain2Names();

        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote("catalog")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"total_partials", number(static_cast<double>(cat.size()))},
            {"w790_partials", number(static_cast<double>(w790Count))},
            {"w890_partials", number(static_cast<double>(w890Count))},
            {"z790_partials", number(static_cast<double>(z790Count))},
            {"w890_ec_rail_count", number(static_cast<double>(w890Specs.size()))},
            {"z790_domain2_count", number(static_cast<double>(z790Domain2.size()))},
            {"z790_timings_row_count", number(static_cast<double>(z790TimingsAdlRows().size()))},
            {"z790_dead_names_stored", number(static_cast<double>(deadProof.storedNameCount))},
            {"z790_descriptors_total", number(static_cast<double>(deadProof.descriptorCount))},
            {"z790_windows_pe_verified", boolean(winBound.windowsPeFormatterVerified)}
        };
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "w790-ec-encode") {
        std::uint64_t rail = 0u;
        if (!opts.getUInt64("--rail", rail, err, 2u, true, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err,
                                  {{"subcommand", quote("w790-w890-z790")}, {"op", quote(op)}});
        }
        if (!opts.hasValue("--mv")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --mv",
                                  {{"subcommand", quote("w790-w890-z790")}, {"op", quote(op)}});
        }
        const W790EcEncodeResult enc = encodeW790BoardEcRail(static_cast<unsigned>(rail),
                                                             opts.getString("--mv"), intelMode);
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"rail", number(static_cast<double>(rail))},
            {"smbus_addr", quote(r9HexString(enc.smbusAddr, 1u))},
            {"command", quote(r9HexString(enc.command, 1u))},
            {"base_mv", number(static_cast<double>(enc.baseMv))},
            {"parsed_mv", number(static_cast<double>(enc.parsedMv))},
            {"wire_byte", quote(r9HexString(enc.wireByte, 1u))},
            {"decoded_back_mv", number(static_cast<double>(enc.decodedBackMv))},
            {"polarity_flip_hazard", boolean(enc.polarityFlipHazard)}
        };
        if (enc.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, enc.error,
                                  "W790 EC rail encoding rejected: " + r9ErrnoMessage(enc.error), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "w890-ec-encode") {
        std::uint64_t rail = 0u;
        if (!opts.getUInt64("--rail", rail, err, 4u, true, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err,
                                  {{"subcommand", quote("w790-w890-z790")}, {"op", quote(op)}});
        }
        if (!opts.hasValue("--mv")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --mv",
                                  {{"subcommand", quote("w790-w890-z790")}, {"op", quote(op)}});
        }
        const W890EcEncodeResult enc = encodeW890BoardEcRail(static_cast<unsigned>(rail),
                                                             opts.getString("--mv"), intelMode);
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"rail", number(static_cast<double>(rail))},
            {"smbus_addr", quote(r9HexString(enc.smbusAddr, 1u))},
            {"command", quote(r9HexString(enc.command, 1u))},
            {"base_mv", number(static_cast<double>(enc.baseMv))},
            {"parsed_mv", number(static_cast<double>(enc.parsedMv))},
            {"clamped_mv", number(static_cast<double>(enc.clampedMv))},
            {"wire_byte", quote(r9HexString(enc.wireByte, 1u))},
            {"decoded_back_mv", number(static_cast<double>(enc.decodedBackMv))},
            {"clamped_upper", boolean(enc.clampedUpper)},
            {"wrap_hazard", boolean(enc.wrapHazard)}
        };
        if (enc.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, enc.error,
                                  "W890 EC rail encoding rejected: " + r9ErrnoMessage(enc.error), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "w890-hidden-clock") {
        const W890HiddenClockState hidden = queryW890HiddenClockControls();
        std::size_t busOps = 99u;
        const int rc = executeW890HiddenClockButtonNoOp(nullptr, nullptr, nullptr, &busOps);
        std::vector<std::string> ctrls;
        for (std::size_t i = 0; i < hidden.controls.size(); ++i) {
            ctrls.push_back(object({
                {"partial_id", quote(hidden.controls[i].partialId)},
                {"control", quote(hidden.controls[i].control)},
                {"kind", quote(hidden.controls[i].kind)},
                {"visible", boolean(hidden.controls[i].visible)},
                {"populated_by_refresh", boolean(hidden.controls[i].populatedByRefresh)},
                {"slot_behavior", quote(hidden.controls[i].slotBehavior)}
            }));
        }
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"clock_reads_issued", number(static_cast<double>(hidden.clockReadsIssued))},
            {"bus_ops_issued", number(static_cast<double>(busOps))},
            {"controls", array(ctrls)}
        };
        return r9EmitEnvelope(out, kCmdName, rc == 0 ? 0 : 3, rc, "", data);
    }

    // --- Live operations ---
    const bool isWriteOp =
        (op == "w790-first-apply" || op == "w890-primary-apply" ||
         op == "w890-dis-ocp" || op == "z790-domain2" || op == "z790-adl-edit");
    const bool isReadOp =
        (op == "w790-refresh" || op == "w890-refresh" ||
         op == "z790-timings-adl" || op == "z790-adl-report");
    if (!isWriteOp && !isReadOp) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Unknown --op for w790-w890-z790: " + op,
                              {{"subcommand", quote("w790-w890-z790")}});
    }

    // Pre-validate op-specific arguments BEFORE opening hardware!
    std::uint64_t settingIndex = 0u;
    std::uint64_t channelSlot = 0u;
    std::uint64_t sagvCount = 1u;
    std::uint64_t targetVal = 1u;
    std::uint64_t coreCount = 8u;
    std::uint64_t logicalCores = 12u;
    if (!opts.getUInt64("--cores", coreCount, err, 256u, false, 8u) ||
        !opts.getUInt64("--logical-cores", logicalCores, err, 512u, false, 12u)) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err,
                              {{"subcommand", quote("w790-w890-z790")}, {"op", quote(op)}});
    }
    if (op == "z790-domain2") {
        if (!opts.getUInt64("--setting-index", settingIndex, err,
                            z790IntelCtlDomain2Names().size() - 1u, true, 0u)) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, err,
                                  {{"subcommand", quote("w790-w890-z790")}, {"op", quote(op)}});
        }
        if (!opts.hasValue("--value")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL, "Missing required option: --value",
                                  {{"subcommand", quote("w790-w890-z790")}, {"op", quote(op)}});
        }
    } else if (op == "z790-adl-edit") {
        if (!opts.hasValue("--ordinal") || !opts.hasValue("--value")) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  "z790-adl-edit requires --ordinal and --value",
                                  {{"subcommand", quote("w790-w890-z790")}, {"op", quote(op)}});
        }
        if (!opts.getUInt64("--channel-slot", channelSlot, err, 3u, false, 0u) ||
            !opts.getUInt64("--sagv-count", sagvCount, err, 4u, false, 1u) ||
            sagvCount == 0u) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  err.empty() ? "--sagv-count must be 1..4" : err,
                                  {{"subcommand", quote("w790-w890-z790")}, {"op", quote(op)}});
        }
    } else if (op == "z790-adl-report") {
        if (!opts.getUInt64("--target", targetVal, err, 4u, false, 1u) || targetVal == 0u) {
            return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                                  err.empty() ? "--target must be 1..4" : err,
                                  {{"subcommand", quote("w790-w890-z790")}, {"op", quote(op)}});
        }
    }

    if (isWriteOp) {
        const int gateRc = r9RequireApplyFlag(opts, "r9-intel-ctl w790-w890-z790 --op " + op, err);
        if (gateRc != 0) {
            return r9EmitEnvelope(out, kCmdName, 2, gateRc, err, {
                {"subcommand", quote("w790-w890-z790")},
                {"op", quote(op)},
                {"hardware_accessed", boolean(false)},
                {"applied", boolean(false)}
            });
        }
    }

    R9CliLazyHardware hw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = hw.acquire(bundle, &err);
    if (acqRc != 0 || !bundle.hasLowLevel()) {
        const int rc = acqRc != 0 ? acqRc : -ENODEV;
        return r9EmitEnvelope(out, kCmdName, 3, rc,
                              err.empty() ? r9ErrnoMessage(rc) : err,
                              {{"subcommand", quote("w790-w890-z790")},
                               {"op", quote(op)},
                               {"hardware_accessed", boolean(false)}});
    }

    Fields guardExtra = {{"op", quote(op)}};
    if (isWriteOp) {
        guardExtra.push_back(std::make_pair(std::string("applied"), boolean(false)));
    }
    const int hostRc = guardIntelLiveHost(bundle, out, "w790-w890-z790", guardExtra);
    if (hostRc != 0) return hostRc;

    if (op == "w790-refresh") {
        const W790RefreshResult r = executeW790Refresh(*bundle.ec, *bundle.ecSmbus, intelMode);
        std::vector<std::string> labels;
        for (std::size_t i = 0; i < r.labels.size(); ++i) {
            labels.push_back(object({
                {"control", quote(r.labels[i].control)},
                {"name", quote(r.labels[i].name)},
                {"available", boolean(r.labels[i].available)},
                {"value", number(static_cast<double>(r.labels[i].value))},
                {"display", quote(r.labels[i].display)}
            }));
        }
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"ec_gate_leaked", boolean(r.ecGateLeaked)},
            {"mc_vccd_present", boolean(r.mcVccdPresent)},
            {"labels_updated", number(static_cast<double>(r.labelsUpdated))},
            {"labels", array(labels)}
        };
        if (r.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, r.error,
                                  "W790 refresh failed: " + r9ErrnoMessage(r.error), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "w790-first-apply") {
        W790FirstApplyState st;
        W790FirstApplyEdits edits;
        edits.lineEdit = opts.getString("--vcore-in");
        edits.lineEdit_2 = opts.getString("--fivra-in");
        edits.lineEdit_3 = opts.getString("--faon-in");
        edits.lineEdit_4 = opts.getString("--ehv-in");
        edits.lineEdit_5 = opts.getString("--mc-vccd");
        edits.lineEdit_6 = opts.getString("--pch-v082");
        edits.lineEdit_7 = opts.getString("--pch-v105");
        edits.lineEdit_8 = opts.getString("--vnn-main");
        const W790FirstApplyResult r = executeW790FirstApply(*bundle.ec, *bundle.ecSmbus,
                                                             st, edits, intelMode);
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(r.error == 0)},
            {"ec_gate_leaked", boolean(r.ecGateLeaked)},
            {"committed_controls", array(quoteStringVec(r.committedControls))},
            {"polarity_flip_warnings", array(quoteStringVec(r.polarityFlipWarnings))},
            {"wire_log", array(quoteStringVec(r.wireLog))},
            {"dialog_title", quote(r.dialogTitle)},
            {"dialog_body", quote(r.dialogBody)}
        };
        if (r.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, r.error,
                                  r.dialogBody.empty() ? r9ErrnoMessage(r.error) : r.dialogBody, data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "w890-refresh") {
        const W890RefreshResult r = executeW890Refresh(*bundle.ec, *bundle.ecSmbus,
                                                       opts.hasFlag("--probe-b4"), intelMode);
        std::vector<std::string> labels;
        for (std::size_t i = 0; i < r.labels.size(); ++i) {
            labels.push_back(object({
                {"control", quote(r.labels[i].control)},
                {"name", quote(r.labels[i].name)},
                {"value", number(static_cast<double>(r.labels[i].value))},
                {"display", quote(r.labels[i].display)}
            }));
        }
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"ec_gate_leaked", boolean(r.ecGateLeaked)},
            {"clock_reads_issued", number(static_cast<double>(r.clockReadsIssued))},
            {"labels_updated", number(static_cast<double>(r.labelsUpdated))},
            {"labels", array(labels)}
        };
        if (r.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, r.error,
                                  "W890 refresh failed: " + r9ErrnoMessage(r.error), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "w890-primary-apply") {
        W890PrimaryApplyState st;
        W890PrimaryApplyEdits edits;
        edits.lineEdit = opts.getString("--vcore-in");
        edits.lineEdit_2 = opts.getString("--fivra-in");
        edits.lineEdit_3 = opts.getString("--faon-in");
        edits.lineEdit_4 = opts.getString("--ehv-in");
        edits.lineEdit_5 = opts.getString("--mc-vccd0");
        edits.lineEdit_9 = opts.getString("--mc-vccd1");
        edits.lineEdit_6 = opts.getString("--pch-v082");
        edits.lineEdit_7 = opts.getString("--pch-v105");
        edits.lineEdit_8 = opts.getString("--vnn-main");
        edits.lineEdit_10 = opts.getString("--cpu-3v3");
        edits.lineEdit_11 = opts.getString("--pch-v18a");
        const W890PrimaryApplyResult r = executeW890PrimaryApply(*bundle.ec, *bundle.ecSmbus,
                                                                 st, edits,
                                                                 opts.hasFlag("--probe-b4"),
                                                                 intelMode);
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(r.error == 0)},
            {"ec_gate_leaked", boolean(r.ecGateLeaked)},
            {"committed_controls", array(quoteStringVec(r.committedControls))},
            {"wrap_hazard_controls", array(quoteStringVec(r.wrapHazardControls))},
            {"wire_log", array(quoteStringVec(r.wireLog))},
            {"dialog_title", quote(r.dialogTitle)},
            {"dialog_body", quote(r.dialogBody)}
        };
        if (r.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, r.error,
                                  r.dialogBody.empty() ? r9ErrnoMessage(r.error) : r.dialogBody, data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "w890-dis-ocp") {
        const W890DisOcpResult r = executeW890DisOcp(*bundle.ec, *bundle.ecSmbus, intelMode, true);
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(r.error == 0)},
            {"page0_reg46_written", boolean(r.page0Reg46Written)},
            {"page1_reg46_written", boolean(r.page1Reg46Written)},
            {"step_count", number(static_cast<double>(r.steps.size()))}
        };
        if (r.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, r.error,
                                  "W890 DisOCP failed: " + r9ErrnoMessage(r.error), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "z790-timings-adl") {
        Z790TimingsAdlConfig cfg;
        cfg.isDdr5 = !opts.hasFlag("--ddr4");
        cfg.isArl = opts.hasFlag("--arl");
        cfg.isAdl = !cfg.isArl;
        const Z790TimingsAdlResult r = executeZ790TimingsAdl(*bundle.lowLevel, cfg, intelMode);
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(r.totalMmioReads > 0u)},
            {"mchbar", quote(r9HexString(r.mchbar, 8u))},
            {"pci_device_matched", quote(r9HexString(r.pciDeviceMatched, 2u))},
            {"selected_bank", number(static_cast<double>(r.selectedBank))},
            {"bank_delta", quote(r9HexString(r.bankDelta, 4u))},
            {"total_mmio_reads", number(static_cast<double>(r.totalMmioReads))},
            {"trtp_legacy_bug_active", boolean(r.trtpLegacyBugActive)},
            {"row_count", number(static_cast<double>(r.values.size()))},
            {"formatted_text", quote(r.formattedText)}
        };
        if (r.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, r.error,
                                  "Z790 timings_adl read failed: " + r9ErrnoMessage(r.error), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "z790-adl-report") {
        int repErr = 0;
        const std::string report = formatZ790AdlTimingsReport(
            *bundle.lowLevel, static_cast<std::uint8_t>(targetVal),
            static_cast<unsigned>(maxPolls), &repErr);
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(repErr != -ENODEV)},
            {"target", number(static_cast<double>(targetVal))},
            {"report", quote(report)}
        };
        if (repErr != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, repErr,
                                  "Z790 ADL timings report failed: " + r9ErrnoMessage(repErr), data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    if (op == "z790-domain2") {
        Z790IntelCtlPlatformState plat;
        plat.physCores = static_cast<unsigned>(coreCount);
        plat.logicalCores = static_cast<unsigned>(logicalCores);
        plat.maxOcmbPolls = static_cast<unsigned>(maxPolls);

        Z790IntelCtlDomain2Request req;
        req.domain2Index = static_cast<unsigned>(settingIndex);
        req.valueText = opts.getString("--value");
        req.auxCoreEditText = opts.getString("--aux-core");

        const Z790IntelCtlDomain2Result r = executeZ790IntelCtlDomain2(*bundle.lowLevel, plat,
                                                                       req, intelMode);
        const Fields data = {
            {"subcommand", quote("w790-w890-z790")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"domain2_index", number(static_cast<double>(r.domain2Index))},
            {"setting_name", quote(r.settingName)},
            {"applied", boolean(r.error == 0)},
            {"tau_pl1_window_fixed", boolean(r.tauPl1WindowFixed)},
            {"tau_pl2_window_bug_reproduced", boolean(r.tauPl2WindowBugReproduced)},
            {"dialog_title", quote(r.dialogTitle)},
            {"dialog_body", quote(r.dialogBody)},
            {"ops_log", array(quoteStringVec(r.opsLog))}
        };
        if (r.error != 0) {
            return r9EmitEnvelope(out, kCmdName, 3, r.error,
                                  r.dialogBody.empty() ? r9ErrnoMessage(r.error) : r.dialogBody, data);
        }
        return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
    }

    // op == "z790-adl-edit"
    Z790AdlTimingsEditRequest req;
    req.ordinalText = opts.getString("--ordinal");
    req.valueText = opts.getString("--value");
    req.channelSlot = static_cast<unsigned>(channelSlot);
    req.sagvCount = static_cast<unsigned>(sagvCount);
    req.maxOcmbPolls = static_cast<unsigned>(maxPolls);

    const Z790AdlTimingsEditResult r = executeZ790AdlTimingsEdit(*bundle.lowLevel, req, intelMode);
    const Fields data = {
        {"subcommand", quote("w790-w890-z790")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(r.error != -ENODEV)},
        {"applied", boolean(r.error == 0)},
        {"written_field_value", number(static_cast<double>(r.writtenFieldValue))},
        {"cmd_rate_bug_fixed", boolean(r.cmdRateBugFixed)},
        {"cmd_rate_bug_reproduced", boolean(r.cmdRateBugReproduced)},
        {"broadcast_target_zero_issued", boolean(r.broadcastTargetZeroIssued)},
        {"ocmb_write_count", number(static_cast<double>(r.ocmbWrites.size()))},
        {"dialog_title", quote(r.dialogTitle)},
        {"dialog_body", quote(r.dialogBody)}
    };
    if (r.error != 0) {
        return r9EmitEnvelope(out, kCmdName, 3, r.error,
                              r.dialogBody.empty() ? r9ErrnoMessage(r.error) : r.dialogBody, data);
    }
    return r9EmitEnvelope(out, kCmdName, 0, 0, "", data);
}

} // namespace

bool isR9D07Command(const std::string &name) {
    return name == kCmdName;
}

int runR9D07Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    if (args.empty() || args[0] != kCmdName) {
        return r9EmitEnvelope(out, args.empty() ? std::string() : args[0], 2, -EINVAL,
                              "Unknown D07 command", {});
    }
    if (args.size() < 2u) {
        return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                              "Missing subcommand for r9-intel-ctl", {});
    }

    const std::string &sub = args[1];
    if (sub == "launch-audit") return handleLaunchAudit(args, out, factory);
    if (sub == "nvl-status") return handleNvlStatus(args, out, factory);
    if (sub == "gnr-vidtable") return handleGnrVidTable(args, out, factory);
    if (sub == "apply-voltage") return handleApplyVoltage(args, out, factory);
    if (sub == "apply-ratios") return handleApplyRatios(args, out, factory);
    if (sub == "apply-fabric") return handleApplyFabric(args, out, factory);
    if (sub == "apply-npu") return handleApplyNpu(args, out, factory);
    if (sub == "apply-ngu") return handleApplyNgu(args, out, factory);
    if (sub == "apply-gt") return handleApplyGt(args, out, factory);
    if (sub == "water-preset") return handleWaterPreset(args, out, factory);
    if (sub == "profile-save") return handleProfileSave(args, out, factory);
    if (sub == "profile-load") return handleProfileLoad(args, out, factory);
    if (sub == "w790-w890-z790") return handleW790W890Z790(args, out, factory);

    return r9EmitEnvelope(out, kCmdName, 2, -EINVAL,
                          "Unknown r9-intel-ctl subcommand: " + sub,
                          {{"subcommand", quote(sub)}});
}

const char *r9D07HelpAppendix() {
    return "\nR9 Domain D07 Intel Controls & W790/W890/Z790 commands:\n"
           "  r9-intel-ctl launch-audit [--live] [--is-nvl|--is-gnr-sp|--is-arl|--is-adl|--is-amd]\n"
           "                            [--cores N] [--hedt-id N] [--capture FILE] [--json]\n"
           "  r9-intel-ctl nvl-status   [--mchbar HEX] [--regbar HEX] [--cpu N] [--init-probe]\n"
           "                            [--lvr-only --lvr-raw N --lvr-idx N] [--capture FILE] [--json]\n"
           "  r9-intel-ctl gnr-vidtable [--live [--is-nvl]] [--cores N] [--core-vids CSV] [--core-ratios CSV]\n"
           "                            [--favored CSV] [--capture FILE] [--json]\n"
           "  r9-intel-ctl apply-voltage --domain N --mv VAL [--vmode adaptive|manual|offset]\n"
           "                             [--family ctl6|ctl2|ctl3] [--vlimits CSV] --apply [--json]\n"
           "  r9-intel-ctl apply-ratios [--action trl|synch-p|synch-e|ring|specific-core|add-bin-p|add-bin-e|maxout|setting|memss]\n"
           "                            [--p-ratios CSV] [--e-ratios CSV] [--synch-p VAL] [--ring N]\n"
           "                            [--core-ratios CSV] [--memss-ratio N] --apply [--json]\n"
           "  r9-intel-ctl apply-fabric --ccd0-min N --ccd0-max N [--ccd1-min N --ccd1-max N]\n"
           "                            --freq-mhz F --apply [--json]\n"
           "  r9-intel-ctl apply-npu    --ratio N [--pci-toggle auto|required|skip] --apply [--json]\n"
           "  r9-intel-ctl apply-ngu    --ratio N [--family nvl|arl] [--mchbar HEX] --apply [--json]\n"
           "  r9-intel-ctl apply-gt     --ratio N --apply [--json]\n"
           "  r9-intel-ctl water-preset [--family ctl6|ctl5] [--cpu-brand TEXT] [--cores N] [--sp N] --apply [--json]\n"
           "  r9-intel-ctl profile-save --file PATH [--format ctl6|ctl5|ctl3|ctl2] [--live] [--json]\n"
           "  r9-intel-ctl profile-load --file PATH [--format ctl6|ctl5|ctl3|ctl2] [--apply] [--json]\n"
           "  r9-intel-ctl w790-w890-z790 [--op catalog|w790-ec-encode|w890-ec-encode|w890-hidden-clock|\n"
           "                              w790-refresh|w790-first-apply|w890-refresh|w890-primary-apply|\n"
           "                              w890-dis-ocp|z790-timings-adl|z790-adl-report|z790-domain2|z790-adl-edit]\n"
           "                              [--capture FILE] [--apply] [--json]\n";
}

} } // namespace octool::cli
