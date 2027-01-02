// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d08_cmd.h"

#include "json.h"
#include "r9_cli_common.h"
#include "core/board_panel.h"
#include "core/bounded_json.h"
#include "core/r8_bus_vrm.h"
#include "core/r8_unported_panels.h"
#include "core/r84_s04b_xoc_pm_tools.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <memory>
#include <ostream>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace cli {

namespace {

using namespace core;
using namespace core::r84_s04b;

const char *const kD08Command = "r9-intel-xoc-pm";
constexpr std::size_t kMaxCliCpus = 256u;

std::string trimAscii(const std::string &s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1u);
}

std::string toLowerAscii(const std::string &s) {
    std::string out = s;
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

std::string jsonStringArray(const std::vector<std::string> &items) {
    std::vector<std::string> encoded;
    encoded.reserve(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        encoded.push_back(quote(items[i]));
    }
    return array(encoded);
}

std::string jsonDoubleArray(const std::vector<double> &vals) {
    std::vector<std::string> encoded;
    encoded.reserve(vals.size());
    for (std::size_t i = 0; i < vals.size(); ++i) {
        encoded.push_back(number(vals[i]));
    }
    return array(encoded);
}

std::string jsonUintArray(const std::vector<std::uint8_t> &vals) {
    std::vector<std::string> encoded;
    encoded.reserve(vals.size());
    for (std::size_t i = 0; i < vals.size(); ++i) {
        encoded.push_back(number(static_cast<double>(vals[i])));
    }
    return array(encoded);
}

std::string jsonHex32Array(const std::vector<std::uint32_t> &vals) {
    std::vector<std::string> encoded;
    encoded.reserve(vals.size());
    for (std::size_t i = 0; i < vals.size(); ++i) {
        encoded.push_back(quote(r9HexString(vals[i], 4u)));
    }
    return array(encoded);
}

std::string jsonCoreSamples(const std::vector<CoreMonitorSample> &cores) {
    std::vector<std::string> items;
    items.reserve(cores.size());
    for (std::size_t i = 0; i < cores.size(); ++i) {
        const CoreMonitorSample &c = cores[i];
        items.push_back(object({
            {"cpu", number(static_cast<double>(c.cpuIndex))},
            {"ratio", number(c.ratio)},
            {"freq_mhz", number(static_cast<double>(c.freqMhz))},
            {"vid_mv", number(static_cast<double>(c.vidMv))},
            {"dts_temp_c", number(static_cast<double>(c.dtsTempC))},
            {"eff_freq_mhz", number(c.effFreqMhz)},
            {"used_msr196", boolean(c.usedMsr196)}
        }));
    }
    return array(items);
}

std::string jsonClipping(const ClippingSummary &clip) {
    return object({
        {"therm_status_log", quote(r9HexString(clip.thermStatusLog, 4u))},
        {"core_perf_limit_reasons", quote(r9HexString(clip.corePerfLimitReasons, 4u))},
        {"ring_perf_limit_reasons", quote(r9HexString(clip.ringPerfLimitReasons, 4u))}
    });
}

void appendStatusFields(Fields &data, const ActionStatus &st) {
    data.push_back(std::make_pair("quirks", jsonStringArray(st.quirksTriggered)));
    data.push_back(std::make_pair("ops_log", jsonStringArray(st.opsLog)));
    data.push_back(std::make_pair("dialog_shown", boolean(st.dialogShown)));
    data.push_back(std::make_pair("dialog_title", quote(st.dialogTitle)));
    data.push_back(std::make_pair("dialog_body", quote(st.dialogBody)));
}

int emitUsageError(std::ostream &out, const std::string &cmd, const std::string &msg) {
    return r9EmitEnvelope(out, cmd, 2, -EINVAL, msg, {});
}

int emitOpError(std::ostream &out,
                const std::string &cmd,
                int err,
                const std::string &msg,
                const Fields &data = Fields()) {
    const int normalized = (err == 0) ? -EIO : (err > 0 ? -err : err);
    const std::string detail = msg.empty() ? r9ErrnoMessage(normalized) : msg;
    return r9EmitEnvelope(out, cmd, 3, normalized, detail, data);
}

int requireIntelLiveHostOrEmit(const R9LiveTransportBundle &bundle,
                               const std::string &subcommand,
                               std::ostream &out) {
    std::string vendor;
    const int rc = r9RequireIntelLiveHost(bundle, &vendor);
    if (rc != 0) {
        const std::string detail = vendor.empty()
            ? std::string("Intel-only command refused on non-Intel host")
            : ("Intel-only command refused on non-Intel host (" + vendor + ")");
        return emitOpError(out, kD08Command, rc, detail, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)},
            {"cpu_vendor", quote(vendor)}
        });
    }
    return 0;
}

int requireIntelLiveGenOrEmit(const R9LiveTransportBundle &bundle,
                              std::uint32_t allowedMask,
                              const std::string &subcommand,
                              const std::string &targetGenLabel,
                              std::ostream &out) {
    if (const int hostRc = requireIntelLiveHostOrEmit(bundle, subcommand, out)) {
        return hostRc;
    }
    std::string genDetail;
    const int rc = r9RequireIntelLiveGen(bundle, allowedMask, &genDetail);
    if (rc != 0) {
        const std::string detail = genDetail.empty()
            ? (targetGenLabel + "-only command refused on unsupported Intel CPU generation")
            : (targetGenLabel + "-only command refused on unsupported Intel CPU generation (" + genDetail + ")");
        return emitOpError(out, kD08Command, rc, detail, {
            {"subcommand", quote(subcommand)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(false)},
            {"required_generation", quote(targetGenLabel)},
            {"detected_generation", quote(genDetail)}
        });
    }
    return 0;
}

bool parseExecutionModeOpt(const R9CliOptions &opts,
                           ExecutionMode &outMode,
                           std::string &errorOut) {
    outMode = ExecutionMode::SafeHardwareWrite;
    if (!opts.hasValue("--mode")) return true;
    const std::string raw = toLowerAscii(trimAscii(opts.getString("--mode")));
    if (raw == "safe") {
        outMode = ExecutionMode::SafeHardwareWrite;
        return true;
    }
    if (raw == "replay") {
        outMode = ExecutionMode::FaithfulElfReplay;
        return true;
    }
    errorOut = "Invalid --mode value (expected safe or replay): " + opts.getString("--mode");
    return false;
}

const char *executionModeName(ExecutionMode mode) {
    return (mode == ExecutionMode::FaithfulElfReplay) ? "replay" : "safe";
}

bool parseCpuCsvString(const std::string &csv,
                       std::vector<unsigned> &out,
                       std::string &errorOut) {
    out.clear();
    std::set<unsigned> seen;
    std::size_t start = 0u;
    while (start <= csv.size()) {
        const std::size_t comma = csv.find(',', start);
        const std::string token = trimAscii(
            (comma == std::string::npos) ? csv.substr(start) : csv.substr(start, comma - start));
        std::uint64_t val = 0u;
        if (token.empty() || !R9CliOptions::parseUInt64(token, val, 1023u)) {
            errorOut = "Invalid CPU index in list: " + csv;
            return false;
        }
        const unsigned cpu = static_cast<unsigned>(val);
        if (!seen.insert(cpu).second) {
            errorOut = "Duplicate CPU index in list: " + token;
            return false;
        }
        if (out.size() >= kMaxCliCpus) {
            errorOut = "CPU list exceeds maximum size";
            return false;
        }
        out.push_back(cpu);
        if (comma == std::string::npos) break;
        start = comma + 1u;
    }
    if (out.empty()) {
        errorOut = "Empty CPU list";
        return false;
    }
    return true;
}

bool parseDoubleCsvString(const std::string &csv,
                          std::vector<double> &out,
                          double minVal,
                          double maxVal,
                          std::string &errorOut) {
    out.clear();
    std::size_t start = 0u;
    while (start <= csv.size()) {
        const std::size_t comma = csv.find(',', start);
        const std::string token = trimAscii(
            (comma == std::string::npos) ? csv.substr(start) : csv.substr(start, comma - start));
        double val = 0.0;
        if (token.empty() || !R9CliOptions::parseDouble(token, val, minVal, maxVal)) {
            errorOut = "Invalid numeric list element: " + csv;
            return false;
        }
        if (out.size() >= kMaxCliCpus) {
            errorOut = "Numeric list exceeds maximum size";
            return false;
        }
        out.push_back(val);
        if (comma == std::string::npos) break;
        start = comma + 1u;
    }
    if (out.empty()) {
        errorOut = "Empty numeric list";
        return false;
    }
    return true;
}

bool resolveCpuList(const R9CliOptions &opts,
                    std::vector<unsigned> &cpusOut,
                    std::string &errorOut) {
    cpusOut.clear();
    const bool hasCpu = opts.hasValue("--cpu");
    const bool hasCpus = opts.hasValue("--cpus");
    if (hasCpu && hasCpus) {
        errorOut = "Conflicting options: specify either --cpu or --cpus, not both";
        return false;
    }
    if (hasCpus) {
        return parseCpuCsvString(opts.getString("--cpus"), cpusOut, errorOut);
    }
    std::uint64_t cpu = 0u;
    if (!opts.getUInt64("--cpu", cpu, errorOut, 1023u, false, 0u)) return false;
    cpusOut.push_back(static_cast<unsigned>(cpu));
    return true;
}

bool buildCoreDescriptors(const R9CliOptions &opts,
                          const std::vector<unsigned> &cpus,
                          std::vector<CoreDescriptor> &out,
                          std::string &errorOut,
                          bool allowECpus = true,
                          bool allowFusedVids = true,
                          bool allowLiveBclk = false) {
    out.clear();
    std::set<unsigned> ecpuSet;
    if (allowECpus && opts.hasValue("--ecpus")) {
        std::vector<unsigned> ecpus;
        if (!parseCpuCsvString(opts.getString("--ecpus"), ecpus, errorOut)) return false;
        for (std::size_t i = 0; i < ecpus.size(); ++i) {
            ecpuSet.insert(ecpus[i]);
        }
    }

    std::uint64_t fusedRatio = 50u;
    if (!opts.getUInt64("--fused-ratio", fusedRatio, errorOut, 120u, false, 50u)) return false;

    double defaultFusedVid = 1100.0;
    if (!opts.getDouble("--fused-vid", defaultFusedVid, errorOut, 1.0, 3000.0, false, 1100.0)) {
        return false;
    }

    std::vector<double> fusedVids;
    if (allowFusedVids && opts.hasValue("--fused-vids")) {
        if (!parseDoubleCsvString(opts.getString("--fused-vids"), fusedVids, 1.0, 3000.0, errorOut)) {
            return false;
        }
        if (fusedVids.size() != cpus.size()) {
            errorOut = "--fused-vids count must match CPU count";
            return false;
        }
    }

    std::uint64_t physBase = 0u;
    if (!opts.getUInt64("--phys-id-base", physBase, errorOut, 4095u, false, 0u)) return false;

    const bool useLiveBclk = allowLiveBclk && opts.hasFlag("--live-bclk");

    out.reserve(cpus.size());
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        CoreDescriptor cd;
        cd.cpuIndex = cpus[i];
        cd.physId = static_cast<std::uint32_t>(physBase + i);
        cd.isPCore = (ecpuSet.count(cpus[i]) == 0u);
        cd.ccd = static_cast<unsigned>(i % 2u);
        cd.fusedRatio = static_cast<std::uint8_t>(fusedRatio);
        cd.fusedVidMv = (i < fusedVids.size()) ? fusedVids[i] : defaultFusedVid;
        cd.useLiveBclk = useLiveBclk;
        out.push_back(cd);
    }
    return true;
}

bool validateVrmBusOpt(const R9CliOptions &opts,
                       std::string &busNameOut,
                       std::string &errorOut) {
    busNameOut = toLowerAscii(trimAscii(opts.getString("--vrm-bus", "ec-smbus")));
    if (busNameOut == "ec-smbus" || busNameOut == "mb-smb" || busNameOut == "nvl-i2c") {
        return true;
    }
    errorOut = "Invalid --vrm-bus (expected ec-smbus, mb-smb, or nvl-i2c): " + busNameOut;
    return false;
}

bool validateVrmFamilyOpt(const R9CliOptions &opts,
                          const std::string &key,
                          std::string &familyOut,
                          std::string &errorOut) {
    familyOut = toLowerAscii(trimAscii(opts.getString(key, "auto")));
    if (familyOut == "auto" || familyOut == "3701" || familyOut == "2825" ||
        familyOut == "2901" || familyOut == "1356") {
        return true;
    }
    errorOut = "Invalid " + key + " (expected auto, 3701, 2825, 2901, or 1356): " + familyOut;
    return false;
}

const char *r8VrmFamilyName(R8VrmFamily fam) {
    switch (fam) {
    case R8VrmFamily::Vrm3701: return "vrm3701";
    case R8VrmFamily::Vrm2825: return "vrm2825";
    case R8VrmFamily::Vrm2901: return "vrm2901";
    case R8VrmFamily::Vrm1356: return "vrm1356";
    case R8VrmFamily::Vrm2308: return "vrm2308";
    default: return "unknown";
    }
}

R8ExecutionMode toR8ExecutionMode(ExecutionMode mode) {
    return (mode == ExecutionMode::FaithfulElfReplay)
        ? R8ExecutionMode::FaithfulElfReplay
        : R8ExecutionMode::SafeHardwareWrite;
}

// Bridges the r84_s04b millivolt VRM register contract
// (`kVrmRegVcoreMv=0x0021`, `kVrmRegAuxMv=0x0022`) onto live concrete
// R8VrmController implementations (`R8Vrm3701`, `R8Vrm2825`, `R8Vrm2901`,
// `R8Vrm1356Svid`) with VID encoding/decoding and `R8EcArbitrationGuard`.
class D08LiveVrmAdapter final : public R8VrmController {
public:
    enum {
        kSvid5MvBaseMv = 245,
        kSvid5MvStepMv = 5
    };

    D08LiveVrmAdapter(std::unique_ptr<R8VrmController> inner,
                      R8EcTransport *ec,
                      bool usesEcArb,
                      unsigned vcoreRail,
                      unsigned auxRail,
                      R8ExecutionMode r8Mode)
        : inner_(std::move(inner)),
          ec_(ec),
          usesEcArb_(usesEcArb),
          vcoreRail_(vcoreRail == 0u ? 1u : vcoreRail),
          auxRail_(auxRail == 0u ? 1u : auxRail),
          r8Mode_(r8Mode) {}

    R8VrmFamily family() const override {
        return inner_ ? inner_->family() : R8VrmFamily::Unknown;
    }

    std::uint8_t address() const override {
        return inner_ ? inner_->address() : 0u;
    }

    int setLoopOrPage(std::uint8_t pageOrLoop) override {
        if (!inner_) return -ENODEV;
        return inner_->setLoopOrPage(pageOrLoop);
    }

    R8VrmTransferResult readWord(std::uint16_t reg) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }

        if (reg == kVrmRegVcoreMv || reg == kVrmRegAuxMv) {
            const unsigned rail = (reg == kVrmRegAuxMv) ? auxRail_ : vcoreRail_;
            const R8VrmFamily fam = inner_->family();
            if (fam == R8VrmFamily::Vrm3701) {
                res = static_cast<R8Vrm3701 *>(inner_.get())->readVcore(rail);
                if (res.error == 0) res.rawValue = roundScaledMv(res.scaledValue);
                return res;
            }
            if (fam == R8VrmFamily::Vrm2825) {
                res = static_cast<R8Vrm2825 *>(inner_.get())->readVcore(rail);
                if (res.error == 0) res.rawValue = roundScaledMv(res.scaledValue);
                return res;
            }
            if (fam == R8VrmFamily::Vrm2901) {
                res = static_cast<R8Vrm2901 *>(inner_.get())->readVcore(rail);
                if (res.error == 0) res.rawValue = roundScaledMv(res.scaledValue);
                return res;
            }
            if (fam == R8VrmFamily::Vrm1356) {
                R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
                if (guard.acquireError() != 0) {
                    res.error = guard.acquireError();
                    return res;
                }
                const int pageRc = inner_->setLoopOrPage(static_cast<std::uint8_t>(rail - 1u));
                if (pageRc != 0) {
                    res.error = pageRc;
                } else {
                    res = inner_->readWord(kVrmRegVcoreMv);
                    if (res.error == 0) {
                        const std::uint16_t code = static_cast<std::uint16_t>(res.rawValue & 0xffffu);
                        res.scaledValue = (code == 0u)
                            ? 0.0
                            : static_cast<double>(kSvid5MvBaseMv + static_cast<int>(code) * kSvid5MvStepMv);
                        res.rawValue = roundScaledMv(res.scaledValue);
                    }
                }
                const int relRc = guard.release();
                if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
                if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
                return res;
            }
        }

        R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
        if (guard.acquireError() != 0) {
            res.error = guard.acquireError();
            return res;
        }
        res = inner_->readWord(reg);
        const int relRc = guard.release();
        if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
        if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
        if (res.error == 0 && res.scaledValue == 0.0) {
            res.scaledValue = static_cast<double>(res.rawValue);
        }
        return res;
    }

    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }

        if (reg == kVrmRegVcoreMv || reg == kVrmRegAuxMv) {
            const unsigned rail = (reg == kVrmRegAuxMv) ? auxRail_ : vcoreRail_;
            const int mv = static_cast<int>(value);
            const R8VrmFamily fam = inner_->family();
            if (fam == R8VrmFamily::Vrm3701) {
                res = static_cast<R8Vrm3701 *>(inner_.get())->writeVcore(rail, mv);
                if (res.error == 0) res.rawValue = roundScaledMv(res.scaledValue);
                return res;
            }
            if (fam == R8VrmFamily::Vrm2825) {
                res = static_cast<R8Vrm2825 *>(inner_.get())->writeVcore(rail, mv);
                if (res.error == 0) res.rawValue = roundScaledMv(res.scaledValue);
                return res;
            }
            if (fam == R8VrmFamily::Vrm2901) {
                res = static_cast<R8Vrm2901 *>(inner_.get())->writeVcore(rail, mv);
                if (res.error == 0) res.rawValue = roundScaledMv(res.scaledValue);
                return res;
            }
            if (fam == R8VrmFamily::Vrm1356) {
                if (r8Mode_ == R8ExecutionMode::SafeHardwareWrite && mv != 0) {
                    if (mv < kSvid5MvBaseMv ||
                        (mv - kSvid5MvBaseMv) / kSvid5MvStepMv > 0xffff) {
                        res.error = -EINVAL;
                        return res;
                    }
                }
                R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
                if (guard.acquireError() != 0) {
                    res.error = guard.acquireError();
                    return res;
                }
                res.writeAttempted = true;
                const int pageRc = inner_->setLoopOrPage(static_cast<std::uint8_t>(rail - 1u));
                if (pageRc != 0) {
                    res.error = pageRc;
                } else {
                    const std::uint16_t code = (mv <= 0)
                        ? static_cast<std::uint16_t>(0u)
                        : static_cast<std::uint16_t>((mv - kSvid5MvBaseMv) / kSvid5MvStepMv);
                    res = inner_->writeWord(kVrmRegVcoreMv, code);
                    if (res.error == 0) {
                        res.scaledValue = (code == 0u)
                            ? 0.0
                            : static_cast<double>(kSvid5MvBaseMv + static_cast<int>(code) * kSvid5MvStepMv);
                        res.rawValue = roundScaledMv(res.scaledValue);
                    }
                }
                const int relRc = guard.release();
                if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
                if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
                return res;
            }
        }

        R8EcArbitrationGuard guard(usesEcArb_ ? ec_ : nullptr, &res.resumeError);
        if (guard.acquireError() != 0) {
            res.error = guard.acquireError();
            return res;
        }
        res = inner_->writeWord(reg, value);
        const int relRc = guard.release();
        if (res.resumeError == 0 && relRc != 0) res.resumeError = relRc;
        if (res.error == 0 && res.resumeError != 0) res.error = res.resumeError;
        return res;
    }

    R8VrmTransferResult readDword(std::uint16_t reg) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        return inner_->readDword(reg);
    }

    R8VrmTransferResult writeDword(std::uint16_t reg, std::uint32_t value) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        return inner_->writeDword(reg, value);
    }

    R8VrmTransferResult disableOcp(unsigned channel) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        return inner_->disableOcp(channel);
    }

    R8VrmTransferResult writeSvidCmd(std::uint8_t page,
                                     std::uint8_t cmd,
                                     std::uint32_t data) override {
        R8VrmTransferResult res;
        if (!inner_) { res.error = -ENODEV; return res; }
        return inner_->writeSvidCmd(page, cmd, data);
    }

private:
    static std::uint32_t roundScaledMv(double mv) {
        return static_cast<std::uint32_t>(mv > 0.0 ? std::floor(mv + 0.5) : 0.0);
    }

    std::unique_ptr<R8VrmController> inner_;
    R8EcTransport *ec_;
    bool usesEcArb_;
    unsigned vcoreRail_;
    unsigned auxRail_;
    R8ExecutionMode r8Mode_;
};

std::unique_ptr<R8VrmController> makeCliVrmController(R9LiveTransportBundle &bundle,
                                                      const std::string &busName,
                                                      const std::string &vrmFamilyOpt,
                                                      std::uint16_t preferredTypeId,
                                                      std::uint8_t addr,
                                                      unsigned vcoreRail,
                                                      unsigned auxRail,
                                                      ExecutionMode mode) {
    R8SmbusI2cTransport *activeBus = nullptr;
    R8EcTransport *activeEc = nullptr;
    R8EcPortTransport *activeEcPort = nullptr;
    R8EcSmbusTransport *activeEcSmb = nullptr;
    R8Vrm2308BusMode busMode3701 = R8Vrm2308BusMode::Ec;
    bool usesEcArb = false;

    if (busName == "mb-smb") {
        (void)core::ensureMbSmb(bundle);
        activeBus = bundle.mbSmb.get();
        busMode3701 = R8Vrm2308BusMode::MbSmb;
    } else if (busName == "nvl-i2c") {
        activeBus = bundle.nvlI2c.get();
        busMode3701 = R8Vrm2308BusMode::NvlI2c;
    } else {
        activeBus = bundle.ecSmbus.get();
        activeEc = bundle.ec.get();
        activeEcPort = bundle.ecPort.get();
        activeEcSmb = bundle.ecSmbusConcrete.get();
        busMode3701 = R8Vrm2308BusMode::Ec;
        usesEcArb = (activeEc != nullptr);
    }
    if (!activeBus) return std::unique_ptr<R8VrmController>();

    const R8ExecutionMode r8Mode = toR8ExecutionMode(mode);
    std::string chosen = vrmFamilyOpt;
    if (chosen.empty() || chosen == "auto") {
        if (busName == "nvl-i2c" ||
            preferredTypeId == R8VrmFactory::TypeVrm3701NvlI2c ||
            preferredTypeId == R8VrmFactory::TypeVrm3701Ec ||
            preferredTypeId == ArlXocController::kArlVrmId) {
            chosen = "3701";
        } else if (preferredTypeId == R8VrmFactory::TypeVrm2825 ||
                   preferredTypeId == GnrXocController::kGnrVrmId ||
                   preferredTypeId == 0x0b05u) {
            chosen = "2825";
        } else if (preferredTypeId == R8VrmFactory::TypeVrm2901 ||
                   preferredTypeId == R8VrmFactory::TypeVrm2902 ||
                   preferredTypeId == 0x0b7du) {
            chosen = "2901";
        } else {
            chosen = "1356";
        }
    }

    std::unique_ptr<R8VrmController> inner;
    if (chosen == "3701") {
        inner.reset(new R8Vrm3701(busMode3701, activeBus, activeEc, addr, r8Mode));
    } else if (chosen == "2825") {
        inner.reset(new R8Vrm2825(activeBus, activeEc, addr, r8Mode, activeEcPort));
    } else if (chosen == "2901") {
        inner.reset(new R8Vrm2901(activeBus, activeEc, false, addr, r8Mode));
    } else {
        inner.reset(new R8Vrm1356Svid(activeBus, activeEc, addr, activeEcSmb));
    }

    return std::unique_ptr<R8VrmController>(
        new D08LiveVrmAdapter(std::move(inner), activeEc, usesEcArb, vcoreRail, auxRail, r8Mode));
}

// ===========================================================================
// Concrete Live & File Seams for R8.4-S04b Controllers
// ===========================================================================

class CliFileProfileStore final : public ProfileStore {
public:
    int readBytes(const std::string &path, std::vector<std::uint8_t> &out) override {
        std::string err;
        return r9ReadCaptureFileBytes(path, out, err, kR9MaxCaptureFileBytes);
    }

    int writeBytes(const std::string &path, const std::vector<std::uint8_t> &data) override {
        if (path.empty() || path.find('\0') != std::string::npos) return -EINVAL;
        std::ofstream ofs(path.c_str(), std::ios::binary | std::ios::trunc);
        if (!ofs) return -EIO;
        if (!data.empty()) {
            ofs.write(reinterpret_cast<const char *>(data.data()),
                      static_cast<std::streamsize>(data.size()));
        }
        ofs.flush();
        return ofs.good() ? 0 : -EIO;
    }
};

class CliPlatformEnv final : public PlatformEnv {
public:
    CliPlatformEnv(const std::string &moboOverride = std::string(),
                   const std::string &brandOverride = std::string())
        : moboOverride_(moboOverride), brandOverride_(brandOverride) {}

    std::string motherboardName() const override {
        if (!moboOverride_.empty()) return moboOverride_;
#ifdef __linux__
        std::ifstream ifs("/sys/devices/virtual/dmi/id/board_name");
        std::string line;
        if (ifs && std::getline(ifs, line)) {
            const std::string t = trimAscii(line);
            if (!t.empty()) return t;
        }
#endif
        return "GENERIC_BOARD";
    }

    std::string cpuBrandString() const override {
        if (!brandOverride_.empty()) return brandOverride_;
#ifdef __linux__
        std::ifstream ifs("/proc/cpuinfo");
        std::string line;
        while (ifs && std::getline(ifs, line)) {
            const std::size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            if (trimAscii(line.substr(0u, colon)) == "model name") {
                const std::string t = trimAscii(line.substr(colon + 1u));
                if (!t.empty()) return t;
            }
        }
#endif
        return "Intel Reference CPU";
    }

    bool isProcessRunning(const std::string &) const override { return false; }
    bool findWindowByName(const std::string &) const override { return false; }
    int sendHotkeyF7() override { return -ENOTSUP; }

private:
    std::string moboOverride_;
    std::string brandOverride_;
};

class CliMemCfgSeam final : public PlatformMemCfgSeam {
public:
    explicit CliMemCfgSeam(R8LowLevelBus *bus,
                           const std::vector<CoreDescriptor> *cores = nullptr,
                           double adcRail0Mv = 1150.0,
                           double adcRail1Mv = 1150.0,
                           ExecutionMode mode = ExecutionMode::SafeHardwareWrite)
        : bus_(bus),
          cores_(cores),
          adcRail0Mv_(adcRail0Mv),
          adcRail1Mv_(adcRail1Mv),
          mode_(mode) {}

    int setUfsMinMaxRatio(unsigned ccd, std::uint8_t minRatio, std::uint8_t maxRatio) override {
        if (!bus_) return -ENODEV;
        const unsigned targetCpu = cores_ ? representativeCpuForCcd(*cores_, ccd) : 0u;
        const int rc = writeUfsMinMaxRatioMsr(*bus_, targetCpu, minRatio, maxRatio);
        if (rc == 0) {
            ops.push_back("ufs_ccd" + std::to_string(ccd) + "=" +
                          std::to_string(static_cast<unsigned>(minRatio)) + ":" +
                          std::to_string(static_cast<unsigned>(maxRatio)));
        }
        return rc;
    }

    int setOcTurboRatioLimits(bool isECore, unsigned ccd,
                              const std::vector<std::uint8_t> &ratios) override {
        if (!bus_ || ratios.empty()) return -EINVAL;
        const int rc = writeNvlOcTurboRatioLimitsOcmb(*bus_, isECore, ccd, ratios, mode_);
        if (rc == 0) {
            ops.push_back(std::string(isECore ? "trl_e_ccd" : "trl_p_ccd") +
                          std::to_string(ccd) + "=" +
                          std::to_string(static_cast<unsigned>(ratios.front())));
        }
        return rc;
    }

    bool ccdRepresentativePhysId(unsigned ccd, std::uint32_t &physIdOut) const override {
        if (!cores_ || cores_->empty()) {
            physIdOut = 0u;
            return false;
        }
        physIdOut = representativePhysIdForCcd(*cores_, ccd);
        return true;
    }

    int maxOutAllLimits() override {
        if (!bus_) return -ENODEV;
        const int rc = bus_->msrWrite(0u, kMsrPkgPowerLimit, 0x00007fff00007fffULL);
        if (rc == 0) ops.push_back("max_out_all_limits");
        return rc;
    }

    int readPm1Telemetry(std::vector<double> &valuesOut) override {
        valuesOut.clear();
        if (!bus_) return -ENODEV;
        std::uint64_t pkgEnergy = 0ULL;
        std::uint64_t pkgPowerLimit = 0ULL;
        std::uint64_t uncoreLimit = 0ULL;
        std::uint64_t therm = 0ULL;
        if (bus_->msrRead(0u, kMsrPkgEnergyStatus, pkgEnergy) != 0) pkgEnergy = 0ULL;
        if (bus_->msrRead(0u, kMsrPkgPowerLimit, pkgPowerLimit) != 0) pkgPowerLimit = 0ULL;
        if (bus_->msrRead(0u, kMsrUncoreRatioLimit, uncoreLimit) != 0) uncoreLimit = 0ULL;
        if (bus_->msrRead(0u, kMsrThermStatus, therm) != 0) therm = 0ULL;
        valuesOut.push_back(static_cast<double>(pkgEnergy & 0xffffffffULL));
        valuesOut.push_back(static_cast<double>(pkgPowerLimit & 0x7fffULL));
        valuesOut.push_back(static_cast<double>(uncoreLimit & 0x7fULL));
        valuesOut.push_back(static_cast<double>((therm >> 16) & 0x7fULL));
        return 0;
    }

    int readNvlAdcRailMv(unsigned railIndex, double &mvOut) override {
        mvOut = (railIndex == 0u) ? adcRail0Mv_ : adcRail1Mv_;
        return 0;
    }

    int readNvlAdcVftMv(std::vector<double> &perCoreMvOut) override {
        perCoreMvOut.clear();
        if (!cores_) return 0;
        for (std::size_t i = 0; i < cores_->size(); ++i) {
            double mv = adcRail0Mv_;
            if (bus_) {
                double freq = 0.0;
                int vid = 0;
                if (rdCorePllRatioVoltageNew(*bus_, (*cores_)[i].cpuIndex, freq, vid) == 0 &&
                    vid > 0) {
                    mv = static_cast<double>(vid);
                }
            }
            perCoreMvOut.push_back(mv);
        }
        return 0;
    }

    int printGnrReportSections(
        std::vector<std::pair<std::string, std::string> > &sectionsOut) override {
        sectionsOut.clear();
        const auto &names = IntelReportUiTool::gnrSpReportSectionNames();
        for (std::size_t i = 0; i < names.size(); ++i) {
            std::string body = "offline";
            if (bus_) {
                std::uint64_t val = 0ULL;
                const std::uint32_t probeMsr = (i == 0u) ? kMsrUcodeRev
                                             : (i == 2u) ? kMsrUncoreRatioLimit
                                             : (i == 3u) ? kMsrPkgPowerLimit
                                                         : kMsrPerfStatus;
                if (bus_->msrRead(0u, probeMsr, val) == 0) {
                    body = "msr=" + r9HexString(probeMsr) + " val=" + r9HexString(val, 8u);
                } else {
                    body = "unavailable";
                }
            }
            sectionsOut.push_back(std::make_pair(std::string(names[i]), body));
        }
        return 0;
    }

    std::vector<std::string> ops;

private:
    R8LowLevelBus *bus_;
    const std::vector<CoreDescriptor> *cores_;
    double adcRail0Mv_;
    double adcRail1Mv_;
    ExecutionMode mode_;
};

class CliIgclOcAdapter final : public IgclAdapter {
public:
    explicit CliIgclOcAdapter(R8IgclBackend *backend)
        : backend_(backend), initialized_(false), hasAdapter_(false) {}

    std::uint32_t init() override {
        if (!backend_) return kCtlResultErrorLoad;
        std::uint32_t ctlRes = kCtlResultErrorLoad;
        const int rc = backend_->init(ctlRes);
        if (rc != 0 || ctlRes != kCtlResultSuccess) {
            return (ctlRes == kCtlResultSuccess) ? kCtlResultErrorLoad : ctlRes;
        }
        initialized_ = true;
        return kCtlResultSuccess;
    }

    std::uint32_t enumerateAndWaive(std::uint32_t &adapterCount) override {
        adapterCount = 0u;
        if (!backend_ || !initialized_) return kCtlResultGenericUnknown;
        std::vector<R8ArcAdapterInfo> adapters;
        if (backend_->enumerateAdapters(adapters) != 0) return kCtlResultGenericUnknown;
        adapterCount = static_cast<std::uint32_t>(adapters.size());
        if (adapterCount == 0u) return kCtlResultSuccess;
        if (backend_->setOverclockWaiver(0u) != 0) return kCtlResultGenericUnknown;
        hasAdapter_ = true;
        adapterName_ = adapters[0].name;
        return kCtlResultSuccess;
    }

    std::uint32_t getProperties(IgclOcProps &out) override {
        out = IgclOcProps();
        if (!backend_ || !initialized_ || !hasAdapter_) return kCtlResultGenericUnknown;
        // Linux DRM sysfs fallback exposes read-only telemetry; writable IGCL OC requires libigcl.
        out.supported = false;
        return kCtlResultSuccess;
    }

    std::uint32_t getState(IgclOcState &out) override {
        out = IgclOcState();
        if (!backend_ || !initialized_ || !hasAdapter_) return kCtlResultGenericUnknown;
        R8ArcTelemetrySnapshot snap;
        if (backend_->readTelemetrySample(0u, snap) != 0) return kCtlResultGenericUnknown;
        out.lockFreqMhz = snap.power.gpuFreqMhz;
        out.lockVoltV = snap.power.gpuVoltageV;
        out.lockVoltMvScaled = snap.power.gpuVoltageV * 1000.0;
        out.tempLimitC = snap.power.gpuTempC;
        if (!snap.powerDomains.empty()) {
            out.powerLimitW = snap.powerDomains[0].pl1Mw / 1000.0;
            out.powerLimitMwScaled = snap.powerDomains[0].pl1Mw;
        }
        return kCtlResultSuccess;
    }

    std::uint32_t applyState(const IgclOcState &, bool) override {
        // Read-only DRM sysfs fallback cannot mutate GPU OC state; fail safely.
        return kCtlResultGenericUnknown;
    }

    void close() override {
        if (backend_) backend_->close();
        initialized_ = false;
        hasAdapter_ = false;
    }

    const std::string &adapterName() const { return adapterName_; }

private:
    R8IgclBackend *backend_;
    bool initialized_;
    bool hasAdapter_;
    std::string adapterName_;
};

// ===========================================================================
// Offline Capture Decode Helper (`--capture FILE`, zero hardware access)
// ===========================================================================

bool captureActionMatchesSubcommand(const std::string &sub, const std::string &action) {
    if (sub == "adl-xoc") return action == "adl_xoc";
    if (sub == "arl-xoc") return action == "arl_xoc";
    if (sub == "gnr-xoc") return action == "gnr_xoc";
    if (sub == "nvl-xoc") return action == "nvl_xoc";
    if (sub == "pm0") return action == "intel_pm0";
    if (sub == "pm2") return action == "intel_pm2";
    if (sub == "pm3") return action == "intel_pm3";
    if (sub == "perfbias") {
        return action == "intel_perfbias" ||
               action == "arl_perf_bias" ||
               action == "gnr_sp_perf_bias";
    }
    if (sub == "arc-oc") return action == "arc_oc";
    if (sub == "hgs") return action == "intel_hgs";
    if (sub == "perf-metrics") return action == "intel_perf_metric";
    if (sub == "hedt-tools") {
        return action == "intel_hedt_window" ||
               action == "freq_valid" ||
               action == "intel_report_ui";
    }
    return false;
}

int runOfflineCapture(const std::string &sub,
                      const R9CliOptions &opts,
                      std::ostream &out) {
    if (opts.hasFlag("--apply")) {
        return emitUsageError(out, kD08Command, "Cannot combine --capture with --apply");
    }
    const std::string capturePath = opts.getString("--capture");
    std::string text;
    std::string readErr;
    const int readRc = r9ReadCaptureFileText(capturePath, text, readErr, kR9MaxCaptureFileBytes);
    if (readRc != 0) {
        return emitOpError(out, kD08Command, readRc, readErr, {
            {"subcommand", quote(sub)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)}
        });
    }

    const BoardPanelResult decoded = decodeBoardPanelCapture(text);

    // Special case: `arc_oc` capture intentionally exercises LinuxStubIgclAdapter::init(),
    // which returns -ENODEV (Q01 exit(0) avoided). Surface full offline Q01 diagnostics cleanly.
    if (sub == "arc-oc" && decoded.action == "arc_oc" && decoded.error == -ENODEV) {
        ExecutionMode capMode = ExecutionMode::SafeHardwareWrite;
        try {
            const capture_json::Json root = capture_json::Parser(text, BoardPanelCaptureMaxBytes).parse();
            if (root.has("inputs") && root.at("inputs").kind == capture_json::Json::Object) {
                const capture_json::Json &in = root.at("inputs");
                if (in.has("mode") && in.at("mode").kind == capture_json::Json::String &&
                    in.at("mode").text == "replay") {
                    capMode = ExecutionMode::FaithfulElfReplay;
                }
            }
        } catch (const std::invalid_argument &) {
            // Fall back to safe mode if mode field was absent.
        }
        LinuxStubIgclAdapter stub;
        ArcOcTool tool;
        const ActionStatus st = tool.init(stub, capMode);
        Fields data = {
            {"subcommand", quote(sub)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"board", quote(decoded.board)},
            {"action", quote(decoded.action)},
            {"mode", quote(executionModeName(capMode))},
            {"igcl_result", quote(r9HexString(tool.lastIgclResult(), 4u))},
            {"igcl_error", number(static_cast<double>(st.error))},
            {"device_present", boolean(false)},
            {"fatal_exit_requested", boolean(st.fatalExitRequested)},
            {"q01_exit_avoided", boolean(true)}
        };
        appendStatusFields(data, st);
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    if (decoded.error != 0) {
        return emitOpError(out, kD08Command, decoded.error, decoded.detail, {
            {"subcommand", quote(sub)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"board", quote(decoded.board)},
            {"action", quote(decoded.action)}
        });
    }

    if (!captureActionMatchesSubcommand(sub, decoded.action)) {
        return emitUsageError(
            out, kD08Command,
            "Capture action '" + decoded.action + "' does not match subcommand '" + sub + "'");
    }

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

    const Fields data = {
        {"subcommand", quote(sub)},
        {"offline", boolean(true)},
        {"hardware_accessed", boolean(false)},
        {"board", quote(decoded.board)},
        {"action", quote(decoded.action)},
        {"detail", quote(decoded.detail)},
        {"pci_vendor", quote(r9HexString(decoded.pciVendor, 2u))},
        {"fields", array(fieldItems)}
    };
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 1. adl-xoc (`AdlXocController`)
// ===========================================================================

int runAdlXoc(const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--xoc-risky"
    };
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode", "--vrm-bus", "--vrm-family", "--vrm2940-family",
        "--vrm-addr", "--vrm2940-addr",
        "--delta", "--p-ratio", "--e-ratio", "--ring-ratio", "--core0-temp", "--tcc",
        "--vcore-mv", "--vrm2940-mv", "--ivr-sa-mv", "--ivr-l2-mv", "--profile"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("adl-xoc", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "read")));
    std::string vrmBus;
    std::string vrmFamily;
    std::string vrm2940Family;
    if (!validateVrmBusOpt(opts, vrmBus, err) ||
        !validateVrmFamilyOpt(opts, "--vrm-family", vrmFamily, err) ||
        !validateVrmFamilyOpt(opts, "--vrm2940-family", vrm2940Family, err)) {
        return emitUsageError(out, kD08Command, err);
    }

    std::uint64_t vrmAddr = 0x40u;
    std::uint64_t vrm2940Addr = 0x42u;
    if (!opts.getHex64("--vrm-addr", vrmAddr, err, 0xffu, false, 0x40u) ||
        !opts.getHex64("--vrm2940-addr", vrm2940Addr, err, 0xffu, false, 0x42u)) {
        return emitUsageError(out, kD08Command, err);
    }

    std::int64_t pRatio = 50;
    std::int64_t eRatio = 40;
    std::int64_t ringRatio = 42;
    std::int64_t delta = 0;
    std::int64_t core0Temp = 25;
    std::int64_t tcc = 100;
    if (!opts.getInt64("--p-ratio", pRatio, err, 0, 120, false, 50) ||
        !opts.getInt64("--e-ratio", eRatio, err, 0, 120, false, 40) ||
        !opts.getInt64("--ring-ratio", ringRatio, err, 0, 120, false, 42) ||
        !opts.getInt64("--delta", delta, err, -120, 120, false, 0) ||
        !opts.getInt64("--core0-temp", core0Temp, err, -273, 200, false, 25) ||
        !opts.getInt64("--tcc", tcc, err, 50, 125, false, 100)) {
        return emitUsageError(out, kD08Command, err);
    }

    const bool hasVcore = opts.hasValue("--vcore-mv");
    const bool hasVrm2940 = opts.hasValue("--vrm2940-mv");
    const bool hasIvrSa = opts.hasValue("--ivr-sa-mv");
    const bool hasIvrL2 = opts.hasValue("--ivr-l2-mv");
    std::int64_t vcoreMv = 0;
    std::int64_t vrm2940Mv = 0;
    std::int64_t ivrSaMv = 0;
    std::int64_t ivrL2Mv = 0;
    if (!opts.getInt64("--vcore-mv", vcoreMv, err, -1000, 5000, false, 0) ||
        !opts.getInt64("--vrm2940-mv", vrm2940Mv, err, -1000, 5000, false, 0) ||
        !opts.getInt64("--ivr-sa-mv", ivrSaMv, err, -1000, 5000, false, 0) ||
        !opts.getInt64("--ivr-l2-mv", ivrL2Mv, err, -1000, 5000, false, 0)) {
        return emitUsageError(out, kD08Command, err);
    }

    const bool isHardwareWrite =
        (op == "step-p" || op == "step-e" || op == "step-ring" || op == "apply-voltages");
    const bool isProfileOp = (op == "save-profile" || op == "load-profile");
    if (op != "read" && !isHardwareWrite && !isProfileOp) {
        return emitUsageError(out, kD08Command, "Unknown adl-xoc --op: " + op);
    }
    if (isProfileOp && !opts.hasValue("--profile")) {
        return emitUsageError(out, kD08Command, "Missing required option: --profile");
    }
    if (op == "apply-voltages" && !hasVcore && !hasVrm2940 && !hasIvrSa && !hasIvrL2) {
        return emitUsageError(out, kD08Command,
                              "adl-xoc apply-voltages requires at least one of --vcore-mv, --vrm2940-mv, --ivr-sa-mv, --ivr-l2-mv");
    }
    if (isHardwareWrite) {
        if (r9RequireApplyFlag(opts, "adl-xoc " + op, err) != 0) {
            return emitUsageError(out, kD08Command, err);
        }
    }

    AdlXocController ctrl;
    ctrl.setXocRiskyChecked(opts.hasFlag("--xoc-risky"));
    AdlXocProfile initState;
    initState.vcoreMv = static_cast<int>(vcoreMv);
    initState.vrm2940Mv = static_cast<int>(vrm2940Mv);
    initState.ivrSaMv = static_cast<int>(ivrSaMv);
    initState.ivrL2Mv = static_cast<int>(ivrL2Mv);
    initState.pRatio = static_cast<int>(pRatio);
    initState.eRatio = static_cast<int>(eRatio);
    initState.ringRatio = static_cast<int>(ringRatio);
    ctrl.setState(initState);

    if (op == "save-profile") {
        CliFileProfileStore store;
        const std::string path = opts.getString("--profile");
        const ActionStatus st = ctrl.saveProfile(store, path);
        if (st.error != 0) return emitOpError(out, kD08Command, st.error, "Failed to save ADL XOC profile");
        Fields data = {
            {"subcommand", quote("adl-xoc")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"profile", quote(path)},
            {"vcore_mv", number(static_cast<double>(ctrl.state().vcoreMv))},
            {"p_ratio", number(static_cast<double>(ctrl.state().pRatio))},
            {"e_ratio", number(static_cast<double>(ctrl.state().eRatio))},
            {"ring_ratio", number(static_cast<double>(ctrl.state().ringRatio))}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    if (op == "load-profile" && !opts.hasFlag("--apply")) {
        CliFileProfileStore store;
        const std::string path = opts.getString("--profile");
        const ActionStatus st = ctrl.loadProfile(store, path, nullptr, nullptr, nullptr, mode);
        if (st.error != 0) return emitOpError(out, kD08Command, st.error, "Failed to load ADL XOC profile");
        Fields data = {
            {"subcommand", quote("adl-xoc")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)},
            {"profile", quote(path)},
            {"vcore_mv", number(static_cast<double>(ctrl.state().vcoreMv))},
            {"vrm2940_mv", number(static_cast<double>(ctrl.state().vrm2940Mv))},
            {"ivr_sa_mv", number(static_cast<double>(ctrl.state().ivrSaMv))},
            {"ivr_l2_mv", number(static_cast<double>(ctrl.state().ivrL2Mv))},
            {"p_ratio", number(static_cast<double>(ctrl.state().pRatio))},
            {"e_ratio", number(static_cast<double>(ctrl.state().eRatio))},
            {"ring_ratio", number(static_cast<double>(ctrl.state().ringRatio))}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (const int guardRc = requireIntelLiveGenOrEmit(bundle, kIntelGenAdlRpl, "adl-xoc", "ADL/RPL", out)) return guardRc;

    std::unique_ptr<R8VrmController> vrm6926 = makeCliVrmController(
        bundle, vrmBus, vrmFamily, R8VrmFactory::TypeVrm3701Ec,
        static_cast<std::uint8_t>(vrmAddr), 1u, 2u, mode);
    std::unique_ptr<R8VrmController> vrm2940 = makeCliVrmController(
        bundle, vrmBus, vrm2940Family, R8VrmFactory::TypeVrm2825,
        static_cast<std::uint8_t>(vrm2940Addr), 1u, 1u, mode);
    if (!bundle.lowLevel || !vrm6926 || !vrm2940) {
        return emitOpError(out, kD08Command, -ENODEV, "Required low-level or VRM transport unavailable");
    }

    if (op == "read") {
        const R8VrmTransferResult vcoreRd = vrm6926->readWord(kVrmRegVcoreMv);
        if (vcoreRd.error != 0) return emitOpError(out, kD08Command, vcoreRd.error, "Failed to read ADL VRM6926 VCore");
        const R8VrmTransferResult auxRd = vrm2940->readWord(kVrmRegAuxMv);
        if (auxRd.error != 0) return emitOpError(out, kD08Command, auxRd.error, "Failed to read ADL VRM2940");

        std::uint64_t msr1ad = 0ULL;
        std::uint64_t msr650 = 0ULL;
        std::uint64_t msr620 = 0ULL;
        std::uint64_t msr19c = 0ULL;
        int rc = bundle.lowLevel->msrRead(0u, kMsrTurboRatioLimit, msr1ad);
        if (rc != 0) return emitOpError(out, kD08Command, rc, "Failed to read MSR 0x1AD");
        rc = bundle.lowLevel->msrRead(0u, kMsrAtomTurboLimit, msr650);
        if (rc != 0) return emitOpError(out, kD08Command, rc, "Failed to read MSR 0x650");
        rc = bundle.lowLevel->msrRead(0u, kMsrUncoreRatioLimit, msr620);
        if (rc != 0) return emitOpError(out, kD08Command, rc, "Failed to read MSR 0x620");
        rc = bundle.lowLevel->msrRead(0u, kMsrThermStatus, msr19c);
        if (rc != 0) return emitOpError(out, kD08Command, rc, "Failed to read MSR 0x19C");

        const int liveTempC = static_cast<int>(tcc) - static_cast<int>((msr19c >> 16) & 0x7fu);
        const int curVcore = static_cast<int>(vcoreRd.rawValue);
        const bool ln2PatchEligible =
            ctrl.xocRiskyChecked() && liveTempC == 0 &&
            curVcore > AdlXocController::kPatchMinExclusiveMv &&
            curVcore <= AdlXocController::kPatchMaxInclusiveMv;

        const Fields data = {
            {"subcommand", quote("adl-xoc")},
            {"op", quote("read")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"vrm_family", quote(r8VrmFamilyName(vrm6926->family()))},
            {"vrm2940_family", quote(r8VrmFamilyName(vrm2940->family()))},
            {"vcore_mv", number(static_cast<double>(curVcore))},
            {"vrm2940_mv", number(static_cast<double>(auxRd.rawValue))},
            {"p_ratio", number(static_cast<double>(msr1ad & 0xffu))},
            {"e_ratio", number(static_cast<double>(msr650 & 0xffu))},
            {"ring_ratio", number(static_cast<double>(msr620 & 0x7fu))},
            {"core0_temp_c", number(static_cast<double>(liveTempC))},
            {"xoc_risky", boolean(ctrl.xocRiskyChecked())},
            {"ln2_patch_eligible", boolean(ln2PatchEligible)}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    ActionStatus st;
    if (op == "step-p") {
        st = ctrl.stepBigCoreRatio(*bundle.lowLevel, *vrm6926, static_cast<int>(delta),
                                   static_cast<int>(core0Temp), mode);
    } else if (op == "step-e") {
        st = ctrl.stepSmallCoreRatio(*bundle.lowLevel, static_cast<int>(delta));
    } else if (op == "step-ring") {
        st = ctrl.stepRingRatio(*bundle.lowLevel, static_cast<int>(delta), mode);
    } else if (op == "apply-voltages") {
        AdlXocVoltages v;
        v.vcoreMv = static_cast<int>(vcoreMv);
        v.vrm2940Mv = static_cast<int>(vrm2940Mv);
        v.ivrSaMv = static_cast<int>(ivrSaMv);
        v.ivrL2Mv = static_cast<int>(ivrL2Mv);
        v.applyVcore = hasVcore;
        v.applyVrm2940 = hasVrm2940;
        v.applyIvrSa = hasIvrSa;
        v.applyIvrL2 = hasIvrL2;
        st = ctrl.applyVoltages(*bundle.lowLevel, *vrm6926, *vrm2940, v, mode);
    } else if (op == "load-profile") {
        CliFileProfileStore store;
        st = ctrl.loadProfile(store, opts.getString("--profile"),
                              bundle.lowLevel.get(), vrm6926.get(), vrm2940.get(),
                              mode, nullptr, static_cast<int>(core0Temp));
    }

    Fields data = {
        {"subcommand", quote("adl-xoc")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(st.error == 0)},
        {"mode", quote(executionModeName(mode))},
        {"vrm_family", quote(r8VrmFamilyName(vrm6926->family()))},
        {"vrm2940_family", quote(r8VrmFamilyName(vrm2940->family()))},
        {"vcore_mv", number(static_cast<double>(ctrl.state().vcoreMv))},
        {"vrm2940_mv", number(static_cast<double>(ctrl.state().vrm2940Mv))},
        {"ivr_sa_mv", number(static_cast<double>(ctrl.state().ivrSaMv))},
        {"ivr_l2_mv", number(static_cast<double>(ctrl.state().ivrL2Mv))},
        {"p_ratio", number(static_cast<double>(ctrl.state().pRatio))},
        {"e_ratio", number(static_cast<double>(ctrl.state().eRatio))},
        {"ring_ratio", number(static_cast<double>(ctrl.state().ringRatio))},
        {"saved_patch_vcore_mv", number(static_cast<double>(ctrl.savedPatchVcoreMv()))}
    };
    appendStatusFields(data, st);
    if (st.error != 0) return emitOpError(out, kD08Command, st.error, "adl-xoc operation failed", data);
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 2. arl-xoc (`ArlXocController`)
// ===========================================================================

int runArlXoc(const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode", "--vrm-bus", "--vrm-family", "--vrm-addr",
        "--cpu", "--cpus", "--ecpus", "--fused-ratio", "--fused-vid", "--phys-id-base",
        "--p-ratio", "--e-ratio", "--ring-ratio", "--step", "--delta",
        "--vcore-mv", "--pcore-mv", "--ecore-mv", "--v1p8-mv", "--ring-mv", "--profile"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("arl-xoc", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "read")));
    std::string vrmBus;
    std::string vrmFamily;
    if (!validateVrmBusOpt(opts, vrmBus, err) ||
        !validateVrmFamilyOpt(opts, "--vrm-family", vrmFamily, err)) {
        return emitUsageError(out, kD08Command, err);
    }

    std::uint64_t vrmAddr = 0x40u;
    if (!opts.getHex64("--vrm-addr", vrmAddr, err, 0xffu, false, 0x40u)) {
        return emitUsageError(out, kD08Command, err);
    }

    std::vector<unsigned> cpus;
    std::vector<CoreDescriptor> cores;
    if (!resolveCpuList(opts, cpus, err) ||
        !buildCoreDescriptors(opts, cpus, cores, err, true, false, false)) {
        return emitUsageError(out, kD08Command, err);
    }

    double pRatio = 55.0;
    double eRatio = 44.0;
    std::int64_t ringRatio = 40;
    std::int64_t stepSign = 1;
    std::int64_t delta = 1;
    if (!opts.getDouble("--p-ratio", pRatio, err, 0.0, 120.0, false, 55.0) ||
        !opts.getDouble("--e-ratio", eRatio, err, 0.0, 120.0, false, 44.0) ||
        !opts.getInt64("--ring-ratio", ringRatio, err, 0, 120, false, 40) ||
        !opts.getInt64("--step", stepSign, err, -1, 1, false, 1) ||
        !opts.getInt64("--delta", delta, err, -120, 120, false, 1)) {
        return emitUsageError(out, kD08Command, err);
    }

    const bool isHardwareWrite =
        (op == "init" || op == "step-p" || op == "step-e" || op == "step-ring" || op == "apply-voltages");
    const bool isProfileOp = (op == "save-profile" || op == "load-profile");
    if (op != "read" && !isHardwareWrite && !isProfileOp) {
        return emitUsageError(out, kD08Command, "Unknown arl-xoc --op: " + op);
    }
    if (isProfileOp && !opts.hasValue("--profile")) {
        return emitUsageError(out, kD08Command, "Missing required option: --profile");
    }
    if (op == "apply-voltages" &&
        !opts.hasValue("--vcore-mv") && !opts.hasValue("--pcore-mv") &&
        !opts.hasValue("--ecore-mv") && !opts.hasValue("--v1p8-mv") && !opts.hasValue("--ring-mv")) {
        return emitUsageError(out, kD08Command,
                              "arl-xoc apply-voltages requires at least one voltage option");
    }
    if (isHardwareWrite) {
        if (r9RequireApplyFlag(opts, "arl-xoc " + op, err) != 0) {
            return emitUsageError(out, kD08Command, err);
        }
    }

    ArlXocController ctrl;
    ArlXocProfile prof;
    prof.pRatio = pRatio;
    prof.eRatio = eRatio;
    prof.ringRatio = static_cast<int>(ringRatio);
    std::int64_t tmpInt = 0;
    if (opts.hasValue("--vcore-mv") && R9CliOptions::parseInt64(opts.getString("--vcore-mv"), tmpInt, -1000, 5000)) {
        prof.vcoreMv = static_cast<int>(tmpInt);
    }
    if (opts.hasValue("--pcore-mv") && R9CliOptions::parseInt64(opts.getString("--pcore-mv"), tmpInt, -1000, 5000)) {
        prof.pcoreMv = static_cast<int>(tmpInt);
    }
    if (opts.hasValue("--ecore-mv") && R9CliOptions::parseInt64(opts.getString("--ecore-mv"), tmpInt, -1000, 5000)) {
        prof.ecoreMv = static_cast<int>(tmpInt);
    }
    if (opts.hasValue("--ring-mv") && R9CliOptions::parseInt64(opts.getString("--ring-mv"), tmpInt, -1000, 5000)) {
        prof.ringMv = static_cast<int>(tmpInt);
    }
    if (opts.hasValue("--v1p8-mv") && R9CliOptions::parseInt64(opts.getString("--v1p8-mv"), tmpInt, -1000, 5000)) {
        prof.ec1p8Mv = static_cast<int>(tmpInt);
    }
    ctrl.setState(prof);

    if (op == "save-profile" || (op == "load-profile" && !opts.hasFlag("--apply"))) {
        CliFileProfileStore store;
        const std::string path = opts.getString("--profile");
        const ActionStatus st = (op == "save-profile")
            ? ctrl.saveProfile(store, path)
            : ctrl.loadProfile(store, path);
        if (st.error != 0) return emitOpError(out, kD08Command, st.error, "ARL XOC profile I/O failed");
        const Fields data = {
            {"subcommand", quote("arl-xoc")},
            {"op", quote(op)},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"applied", boolean(false)},
            {"profile", quote(path)},
            {"vcore_mv", number(static_cast<double>(ctrl.state().vcoreMv))},
            {"pcore_mv", number(static_cast<double>(ctrl.state().pcoreMv))},
            {"ecore_mv", number(static_cast<double>(ctrl.state().ecoreMv))},
            {"ring_mv", number(static_cast<double>(ctrl.state().ringMv))},
            {"ec_1p8_mv", number(static_cast<double>(ctrl.state().ec1p8Mv))},
            {"p_ratio", number(ctrl.state().pRatio)},
            {"e_ratio", number(ctrl.state().eRatio)},
            {"ring_ratio", number(static_cast<double>(ctrl.state().ringRatio))}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (const int guardRc = requireIntelLiveGenOrEmit(bundle, kIntelGenArl, "arl-xoc", "ARL", out)) return guardRc;

    std::unique_ptr<R8VrmController> vrmParent = makeCliVrmController(
        bundle, vrmBus, vrmFamily, ArlXocController::kArlVrmId,
        static_cast<std::uint8_t>(vrmAddr), 1u, 2u, mode);
    if (!bundle.lowLevel || !vrmParent || !bundle.ecSmbus) {
        return emitOpError(out, kD08Command, -ENODEV, "Required low-level, VRM, or EC-SMBus transport unavailable");
    }

    if (op == "read") {
        const R8VrmTransferResult vcoreRd = vrmParent->readWord(kVrmRegVcoreMv);
        if (vcoreRd.error != 0) return emitOpError(out, kD08Command, vcoreRd.error, "Failed to read ARL VCore");
        double granMinus = 0.0;
        const int grc = readGranularFrequencyMinus(*bundle.lowLevel, cpus[0], false, 0u, granMinus, mode);
        if (grc != 0) return emitOpError(out, kD08Command, grc, "Failed to read granular minus");
        std::uint8_t raw1p8 = 0u;
        const int rc1p8 = bundle.ecSmbus->readByte(kEcSmbus1p8Addr, kEcSmbus1p8Cmd, raw1p8);
        if (rc1p8 != 0) return emitOpError(out, kD08Command, rc1p8, "Failed to read EC-SMBus 0x22:1");
        std::uint64_t msr1ad = 0ULL;
        std::uint64_t msr650 = 0ULL;
        std::uint64_t msr620 = 0ULL;
        (void)bundle.lowLevel->msrRead(0u, kMsrTurboRatioLimit, msr1ad);
        (void)bundle.lowLevel->msrRead(0u, kMsrAtomTurboLimit, msr650);
        (void)bundle.lowLevel->msrRead(0u, kMsrUncoreRatioLimit, msr620);

        const Fields data = {
            {"subcommand", quote("arl-xoc")},
            {"op", quote("read")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"vrm_id", quote(r9HexString(ArlXocController::kArlVrmId, 2u))},
            {"vrm_family", quote(r8VrmFamilyName(vrmParent->family()))},
            {"vcore_mv", number(static_cast<double>(vcoreRd.rawValue))},
            {"ec_1p8_raw", quote(r9HexString(raw1p8, 1u))},
            {"ec_1p8_mv", number(static_cast<double>(decodeEcSmbus1p8V(raw1p8)))},
            {"granular_minus_mhz", number(granMinus)},
            {"p_ratio", number(static_cast<double>(msr1ad & 0xffu))},
            {"e_ratio", number(static_cast<double>(msr650 & 0xffu))},
            {"ring_ratio", number(static_cast<double>(msr620 & 0x7fu))}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    ActionStatus st;
    if (op == "init") {
        st = ctrl.init(*bundle.lowLevel, *vrmParent, mode);
    } else if (op == "step-p") {
        st = ctrl.stepBigCoreRatio(*bundle.lowLevel, cores, static_cast<int>(stepSign), mode);
    } else if (op == "step-e") {
        st = ctrl.stepSmallCoreRatio(*bundle.lowLevel, static_cast<int>(delta));
    } else if (op == "step-ring") {
        st = ctrl.stepRingRatio(*bundle.lowLevel, static_cast<int>(delta), mode);
    } else if (op == "apply-voltages") {
        ArlXocVoltageInputs vin;
        vin.vcoreIn = opts.getString("--vcore-mv");
        vin.pcoreV = opts.getString("--pcore-mv");
        vin.ecoreV = opts.getString("--ecore-mv");
        vin.v1p8Cpu = opts.getString("--v1p8-mv");
        vin.ringV = opts.getString("--ring-mv");
        st = ctrl.applyVoltages(*bundle.lowLevel, *vrmParent, *bundle.ecSmbus, cores, vin, mode);
    } else if (op == "load-profile") {
        CliFileProfileStore store;
        st = ctrl.loadProfile(store, opts.getString("--profile"),
                              *bundle.lowLevel, *vrmParent, *bundle.ecSmbus, cores, mode);
    }

    Fields data = {
        {"subcommand", quote("arl-xoc")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(st.error == 0)},
        {"mode", quote(executionModeName(mode))},
        {"vrm_family", quote(r8VrmFamilyName(vrmParent->family()))},
        {"granular_step_mhz", number(ctrl.granularStepMhz())},
        {"vcore_mv", number(static_cast<double>(ctrl.state().vcoreMv))},
        {"pcore_mv", number(static_cast<double>(ctrl.state().pcoreMv))},
        {"ecore_mv", number(static_cast<double>(ctrl.state().ecoreMv))},
        {"ring_mv", number(static_cast<double>(ctrl.state().ringMv))},
        {"ec_1p8_mv", number(static_cast<double>(ctrl.state().ec1p8Mv))},
        {"p_ratio", number(ctrl.state().pRatio)},
        {"e_ratio", number(ctrl.state().eRatio)},
        {"ring_ratio", number(static_cast<double>(ctrl.state().ringRatio))}
    };
    appendStatusFields(data, st);
    if (st.error != 0) return emitOpError(out, kD08Command, st.error, "arl-xoc operation failed", data);
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 3. gnr-xoc (`GnrXocController`)
// ===========================================================================

int runGnrXoc(const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode", "--vrm-bus", "--vrm-family", "--vrm-addr",
        "--cpu", "--cpus", "--fused-ratio", "--fused-vid", "--fused-vids", "--phys-id-base",
        "--delta", "--ccd-count", "--vcore-mv", "--percore-mv", "--ring-mv",
        "--freq-mhz", "--optimism-scale", "--max-voltage-mv", "--max-freq-mhz", "--min-freq-mhz",
        "--low-thresh-mhz", "--mid-thresh-mhz"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("gnr-xoc", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "read")));
    std::string vrmBus;
    std::string vrmFamily;
    if (!validateVrmBusOpt(opts, vrmBus, err) ||
        !validateVrmFamilyOpt(opts, "--vrm-family", vrmFamily, err)) {
        return emitUsageError(out, kD08Command, err);
    }

    std::uint64_t vrmAddr = 0x40u;
    std::uint64_t ccdCount = 1u;
    std::int64_t delta = 1;
    if (!opts.getHex64("--vrm-addr", vrmAddr, err, 0xffu, false, 0x40u) ||
        !opts.getUInt64("--ccd-count", ccdCount, err, 8u, false, 1u) ||
        !opts.getInt64("--delta", delta, err, -120, 120, false, 1)) {
        return emitUsageError(out, kD08Command, err);
    }
    if (ccdCount == 0u) return emitUsageError(out, kD08Command, "--ccd-count must be >= 1");

    std::vector<unsigned> cpus;
    std::vector<CoreDescriptor> cores;
    if (!resolveCpuList(opts, cpus, err) ||
        !buildCoreDescriptors(opts, cpus, cores, err, false, true, false)) {
        return emitUsageError(out, kD08Command, err);
    }

    double freqMhz = 5500.0;
    double optimism = 100.0;
    double lowThresh = 5500.0;
    double midThresh = 5800.0;
    std::int64_t maxVoltageMv = 1200;
    std::int64_t maxFreqMhz = 5500;
    std::int64_t minFreqMhz = 5400;
    if (!opts.getDouble("--freq-mhz", freqMhz, err, 0.0, 20000.0, false, 5500.0) ||
        !opts.getDouble("--optimism-scale", optimism, err, 0.0, 1000.0, false, 100.0) ||
        !opts.getDouble("--low-thresh-mhz", lowThresh, err, 0.0, 20000.0, false, 5500.0) ||
        !opts.getDouble("--mid-thresh-mhz", midThresh, err, 0.0, 20000.0, false, 5800.0) ||
        !opts.getInt64("--max-voltage-mv", maxVoltageMv, err, 1, 5000, false, 1200) ||
        !opts.getInt64("--max-freq-mhz", maxFreqMhz, err, 100, 12000, false, 5500) ||
        !opts.getInt64("--min-freq-mhz", minFreqMhz, err, 100, 12000, false, 5400)) {
        return emitUsageError(out, kD08Command, err);
    }

    const bool hasVcore = opts.hasValue("--vcore-mv");
    const bool hasPerCore = opts.hasValue("--percore-mv");
    const bool hasRing = opts.hasValue("--ring-mv");
    std::int64_t vcoreMv = 0;
    std::int64_t perCoreMv = 0;
    std::int64_t ringMv = 0;
    if (!opts.getInt64("--vcore-mv", vcoreMv, err, -1000, 5000, false, 0) ||
        !opts.getInt64("--percore-mv", perCoreMv, err, -1000, 5000, false, 0) ||
        !opts.getInt64("--ring-mv", ringMv, err, -1000, 5000, false, 0)) {
        return emitUsageError(out, kD08Command, err);
    }

    const bool isWrite = (op == "init" || op == "step-core" || op == "step-ring" ||
                          op == "apply-voltages" || op == "apply-r23");
    if (op != "read" && op != "predict-r23" && !isWrite) {
        return emitUsageError(out, kD08Command, "Unknown gnr-xoc --op: " + op);
    }
    if (op == "apply-voltages" && !hasVcore && !hasPerCore && !hasRing) {
        return emitUsageError(out, kD08Command,
                              "gnr-xoc apply-voltages requires at least one of --vcore-mv, --percore-mv, --ring-mv");
    }
    if (isWrite) {
        if (r9RequireApplyFlag(opts, "gnr-xoc " + op, err) != 0) {
            return emitUsageError(out, kD08Command, err);
        }
    }

    if (op == "predict-r23") {
        int branch = 0;
        int perr = 0;
        bool q08 = false;
        const double predicted = GnrXocController::predictMinus110CR23Voltage(
            freqMhz, static_cast<double>(cores[0].fusedRatio), cores[0].fusedVidMv,
            optimism, lowThresh, midThresh, mode, branch, perr, q08);
        if (perr != 0) return emitOpError(out, kD08Command, perr, "Invalid GNR R23 prediction inputs");
        const Fields data = {
            {"subcommand", quote("gnr-xoc")},
            {"op", quote("predict-r23")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(executionModeName(mode))},
            {"freq_mhz", number(freqMhz)},
            {"predicted_voltage_mv", number(predicted)},
            {"curve_branch", number(static_cast<double>(branch))},
            {"q08_witnessed", boolean(q08)}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (const int guardRc = requireIntelLiveGenOrEmit(bundle, kIntelGenGnr, "gnr-xoc", "GNR", out)) return guardRc;

    std::unique_ptr<R8VrmController> vrmParent = makeCliVrmController(
        bundle, vrmBus, vrmFamily, GnrXocController::kGnrVrmId,
        static_cast<std::uint8_t>(vrmAddr), 1u, 2u, mode);
    if (!bundle.lowLevel || !vrmParent) {
        return emitOpError(out, kD08Command, -ENODEV, "Required low-level or VRM transport unavailable");
    }

    if (op == "read") {
        const R8VrmTransferResult vcoreRd = vrmParent->readWord(kVrmRegVcoreMv);
        if (vcoreRd.error != 0) return emitOpError(out, kD08Command, vcoreRd.error, "Failed to read GNR VCore");
        std::uint64_t msr1ad = 0ULL;
        std::uint64_t msr620 = 0ULL;
        (void)bundle.lowLevel->msrRead(0u, kMsrTurboRatioLimit, msr1ad);
        (void)bundle.lowLevel->msrRead(0u, kMsrUncoreRatioLimit, msr620);

        int branch = 0;
        int perr = 0;
        bool q08 = false;
        const double predMv = GnrXocController::predictMinus110CR23Voltage(
            freqMhz, static_cast<double>(cores[0].fusedRatio), cores[0].fusedVidMv,
            optimism, lowThresh, midThresh, mode, branch, perr, q08);

        const Fields data = {
            {"subcommand", quote("gnr-xoc")},
            {"op", quote("read")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"vrm_id", quote(r9HexString(GnrXocController::kGnrVrmId, 2u))},
            {"vrm_family", quote(r8VrmFamilyName(vrmParent->family()))},
            {"vcore_mv", number(static_cast<double>(vcoreRd.rawValue))},
            {"core_ratio", number(static_cast<double>(msr1ad & 0xffu))},
            {"ring_ratio", number(static_cast<double>(msr620 & 0x7fu))},
            {"r23_predicted_mv", number(perr == 0 ? predMv : 0.0)},
            {"r23_branch", number(static_cast<double>(branch))}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    GnrXocController ctrl;
    CliMemCfgSeam memCfg(bundle.lowLevel.get(), &cores, 1150.0, 1150.0, mode);

    if (op == "apply-r23") {
        GnrXocR23Config cfg;
        cfg.optimismScale = optimism;
        cfg.maxVoltageMv = static_cast<int>(maxVoltageMv);
        cfg.maxFreqMhz = static_cast<int>(maxFreqMhz);
        cfg.minFreqMhz = static_cast<int>(minFreqMhz);
        cfg.lowCurveThresholdMhz = lowThresh;
        cfg.midCurveThresholdMhz = midThresh;

        const GnrXocR23Result res = ctrl.applyMinus110CR23Config(*bundle.lowLevel, cores, cfg, mode);
        std::vector<std::string> selItems;
        selItems.reserve(res.selections.size());
        for (std::size_t i = 0; i < res.selections.size(); ++i) {
            const GnrXocR23CoreSelection &s = res.selections[i];
            selItems.push_back(object({
                {"cpu", number(static_cast<double>(s.cpuIndex))},
                {"selected_ratio", number(static_cast<double>(s.selectedRatio))},
                {"predicted_voltage_mv", number(s.predictedVoltageMv)},
                {"curve_branch", number(static_cast<double>(s.curveBranchUsed))}
            }));
        }
        Fields data = {
            {"subcommand", quote("gnr-xoc")},
            {"op", quote("apply-r23")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(res.status.error == 0)},
            {"mode", quote(executionModeName(mode))},
            {"xoc_set_emitted", boolean(res.xocSetEmitted)},
            {"selections", array(selItems)}
        };
        appendStatusFields(data, res.status);
        if (res.status.error != 0) return emitOpError(out, kD08Command, res.status.error, "gnr-xoc apply-r23 failed", data);
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    ActionStatus st;
    if (op == "init") {
        st = ctrl.init(*bundle.lowLevel, *vrmParent, mode);
    } else if (op == "step-core") {
        st = ctrl.stepCoreRatio(*bundle.lowLevel, cores, static_cast<int>(delta), mode);
    } else if (op == "step-ring") {
        st = ctrl.stepRingRatio(*bundle.lowLevel, memCfg, static_cast<int>(delta),
                                static_cast<unsigned>(ccdCount), mode);
    } else if (op == "apply-voltages") {
        GnrXocManualVoltages v;
        v.vcoreMv = static_cast<int>(vcoreMv);
        v.perCoreMv = static_cast<int>(perCoreMv);
        v.ringMv = static_cast<int>(ringMv);
        v.applyVcore = hasVcore;
        v.applyPerCore = hasPerCore;
        v.applyRing = hasRing;
        st = ctrl.applyManualVoltages(*bundle.lowLevel, *vrmParent, cores, v, mode);
    }

    Fields data = {
        {"subcommand", quote("gnr-xoc")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(st.error == 0)},
        {"mode", quote(executionModeName(mode))},
        {"vrm_family", quote(r8VrmFamilyName(vrmParent->family()))},
        {"memcfg_ops", jsonStringArray(memCfg.ops)}
    };
    appendStatusFields(data, st);
    if (st.error != 0) return emitOpError(out, kD08Command, st.error, "gnr-xoc operation failed", data);
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 4. nvl-xoc (`NvlXocController`)
// ===========================================================================

int runNvlXoc(const std::vector<std::string> &args,
              std::ostream &out,
              const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode", "--vrm-bus", "--vrm-family", "--vrm-addr", "--checkvrm",
        "--cpu", "--cpus", "--ecpus", "--fused-ratio", "--fused-vid", "--phys-id-base",
        "--ccd-count", "--p-ratio", "--e-ratio", "--ring-ratio", "--step", "--delta",
        "--vcore-mv", "--pcore-mv", "--ecore-mv", "--v1p8-mv", "--ring-mv", "--profile"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("nvl-xoc", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "read")));
    std::string vrmBus;
    std::string vrmFamily;
    if (!validateVrmBusOpt(opts, vrmBus, err) ||
        !validateVrmFamilyOpt(opts, "--vrm-family", vrmFamily, err)) {
        return emitUsageError(out, kD08Command, err);
    }

    std::uint64_t vrmAddr = 0x40u;
    std::uint64_t checkVrmCode = 0u;
    std::uint64_t ccdCount = 2u;
    if (!opts.getHex64("--vrm-addr", vrmAddr, err, 0xffu, false, 0x40u) ||
        !opts.getUInt64("--checkvrm", checkVrmCode, err, 255u, false, 0u) ||
        !opts.getUInt64("--ccd-count", ccdCount, err, 2u, false, 2u)) {
        return emitUsageError(out, kD08Command, err);
    }
    if (ccdCount == 0u) return emitUsageError(out, kD08Command, "--ccd-count must be 1 or 2");

    std::vector<unsigned> cpus;
    std::vector<CoreDescriptor> cores;
    if (!resolveCpuList(opts, cpus, err) ||
        !buildCoreDescriptors(opts, cpus, cores, err, true, false, false)) {
        return emitUsageError(out, kD08Command, err);
    }

    double pRatio = 55.0;
    double eRatio = 45.0;
    std::int64_t ringRatio = 40;
    std::int64_t stepSign = 1;
    std::int64_t delta = 1;
    if (!opts.getDouble("--p-ratio", pRatio, err, 0.0, 120.0, false, 55.0) ||
        !opts.getDouble("--e-ratio", eRatio, err, 0.0, 120.0, false, 45.0) ||
        !opts.getInt64("--ring-ratio", ringRatio, err, 0, 120, false, 40) ||
        !opts.getInt64("--step", stepSign, err, -1, 1, false, 1) ||
        !opts.getInt64("--delta", delta, err, -120, 120, false, 1)) {
        return emitUsageError(out, kD08Command, err);
    }

    const bool isHardwareWrite =
        (op == "init" || op == "step-p" || op == "step-e" || op == "step-ring" ||
         op == "apply-voltages" || op == "load-profile");
    if (op != "read" && op != "save-profile" && !isHardwareWrite) {
        return emitUsageError(out, kD08Command, "Unknown nvl-xoc --op: " + op);
    }
    if ((op == "save-profile" || op == "load-profile") && !opts.hasValue("--profile")) {
        return emitUsageError(out, kD08Command, "Missing required option: --profile");
    }
    if (op == "apply-voltages" &&
        !opts.hasValue("--vcore-mv") && !opts.hasValue("--pcore-mv") &&
        !opts.hasValue("--ecore-mv") && !opts.hasValue("--v1p8-mv") && !opts.hasValue("--ring-mv")) {
        return emitUsageError(out, kD08Command,
                              "nvl-xoc apply-voltages requires at least one voltage option");
    }
    if (isHardwareWrite) {
        if (r9RequireApplyFlag(opts, "nvl-xoc " + op, err) != 0) {
            return emitUsageError(out, kD08Command, err);
        }
    }

    NvlXocController ctrl;
    NvlXocProfile prof;
    prof.pRatio = pRatio;
    prof.eRatio = eRatio;
    prof.ringRatio = static_cast<int>(ringRatio);
    std::int64_t tmpInt = 0;
    if (opts.hasValue("--vcore-mv") && R9CliOptions::parseInt64(opts.getString("--vcore-mv"), tmpInt, -1000, 5000)) {
        prof.vcoreMv = static_cast<int>(tmpInt);
    }
    if (opts.hasValue("--pcore-mv") && R9CliOptions::parseInt64(opts.getString("--pcore-mv"), tmpInt, -1000, 5000)) {
        prof.pcoreMv = static_cast<int>(tmpInt);
    }
    if (opts.hasValue("--ecore-mv") && R9CliOptions::parseInt64(opts.getString("--ecore-mv"), tmpInt, -1000, 5000)) {
        prof.ecoreMv = static_cast<int>(tmpInt);
    }
    if (opts.hasValue("--ring-mv") && R9CliOptions::parseInt64(opts.getString("--ring-mv"), tmpInt, -1000, 5000)) {
        prof.ringMv = static_cast<int>(tmpInt);
    }
    if (opts.hasValue("--v1p8-mv") && R9CliOptions::parseInt64(opts.getString("--v1p8-mv"), tmpInt, -1000, 5000)) {
        prof.ec1p8Mv = static_cast<int>(tmpInt);
    }
    ctrl.setState(prof);

    if (op == "save-profile") {
        CliFileProfileStore store;
        const std::string path = opts.getString("--profile");
        const ActionStatus st = ctrl.saveProfile(store, path);
        if (st.error != 0) return emitOpError(out, kD08Command, st.error, "Failed to save NVL XOC profile");
        const Fields data = {
            {"subcommand", quote("nvl-xoc")},
            {"op", quote("save-profile")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"profile", quote(path)},
            {"vcore_mv", number(static_cast<double>(ctrl.state().vcoreMv))},
            {"p_ratio", number(ctrl.state().pRatio)},
            {"e_ratio", number(ctrl.state().eRatio)},
            {"ring_ratio", number(static_cast<double>(ctrl.state().ringRatio))}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (const int guardRc = requireIntelLiveGenOrEmit(bundle, kIntelGenNvl, "nvl-xoc", "NVL", out)) return guardRc;

    std::uint16_t nvlPreferredVrmId = NvlXocController::selectVrmParentId(static_cast<int>(checkVrmCode));
    if (checkVrmCode == 0x17u) {
        nvlPreferredVrmId = (vrmBus == "nvl-i2c")
            ? R8VrmFactory::TypeVrm3701NvlI2c
            : R8VrmFactory::TypeVrm3701Ec;
    } else if (checkVrmCode == 0x18u) {
        nvlPreferredVrmId = R8VrmFactory::TypeVrm2825;
    }
    std::unique_ptr<R8VrmController> vrmParent = makeCliVrmController(
        bundle, vrmBus, vrmFamily, nvlPreferredVrmId,
        static_cast<std::uint8_t>(vrmAddr), 1u, 2u, mode);
    if (!bundle.lowLevel || !vrmParent || !bundle.ecSmbus) {
        return emitOpError(out, kD08Command, -ENODEV, "Required low-level, VRM, or EC-SMBus transport unavailable");
    }

    if (op == "read") {
        int vcoreMvOut = 0;
        const ActionStatus rf = ctrl.refresh(*vrmParent, vcoreMvOut);
        if (rf.error != 0) return emitOpError(out, kD08Command, rf.error, "Failed to refresh NVL VCore");

        double pllFreqMhz = 0.0;
        int pllVidMv = 0;
        const int pllRc = rdCorePllRatioVoltageNew(*bundle.lowLevel, cpus[0], pllFreqMhz, pllVidMv);
        const std::uint16_t vrmId = NvlXocController::selectVrmParentId(static_cast<int>(checkVrmCode));

        const Fields data = {
            {"subcommand", quote("nvl-xoc")},
            {"op", quote("read")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"vrm_parent_id", quote(r9HexString(vrmId, 2u))},
            {"vrm_family", quote(r8VrmFamilyName(vrmParent->family()))},
            {"vcore_mv", number(static_cast<double>(vcoreMvOut))},
            {"msr196_ok", boolean(pllRc == 0)},
            {"msr196_freq_mhz", number(pllFreqMhz)},
            {"msr196_vid_mv", number(static_cast<double>(pllVidMv))}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    CliMemCfgSeam memCfg(bundle.lowLevel.get(), &cores, 1150.0, 1150.0, mode);
    ActionStatus st;
    if (op == "init") {
        st = ctrl.init(*bundle.lowLevel, *vrmParent, memCfg, static_cast<int>(checkVrmCode), mode);
    } else if (op == "step-p") {
        st = ctrl.stepPCoreRatio(*bundle.lowLevel, memCfg, cores, static_cast<int>(stepSign),
                                 static_cast<unsigned>(ccdCount), mode);
    } else if (op == "step-e") {
        st = ctrl.stepECoreRatio(*bundle.lowLevel, memCfg, cores, static_cast<int>(stepSign),
                                 static_cast<unsigned>(ccdCount), mode);
    } else if (op == "step-ring") {
        st = ctrl.stepRingRatio(*bundle.lowLevel, memCfg, static_cast<int>(delta),
                                static_cast<unsigned>(ccdCount), mode, &cores);
    } else if (op == "apply-voltages") {
        NvlXocVoltageInputs vin;
        vin.vcoreIn = opts.getString("--vcore-mv");
        vin.pcoreV = opts.getString("--pcore-mv");
        vin.ecoreV = opts.getString("--ecore-mv");
        vin.v1p8Cpu = opts.getString("--v1p8-mv");
        vin.ringV = opts.getString("--ring-mv");
        st = ctrl.applyVoltages(*bundle.lowLevel, *vrmParent, *bundle.ecSmbus, cores, vin,
                                static_cast<unsigned>(ccdCount), mode);
    } else if (op == "load-profile") {
        CliFileProfileStore store;
        st = ctrl.loadProfile(store, opts.getString("--profile"),
                              *bundle.lowLevel, *vrmParent, *bundle.ecSmbus, memCfg,
                              cores, static_cast<unsigned>(ccdCount), mode);
    }

    Fields data = {
        {"subcommand", quote("nvl-xoc")},
        {"op", quote(op)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(st.error == 0)},
        {"mode", quote(executionModeName(mode))},
        {"vrm_parent_id", quote(r9HexString(ctrl.selectedVrmId(), 2u))},
        {"vrm_family", quote(r8VrmFamilyName(vrmParent->family()))},
        {"label_14_text", quote(ctrl.label14Text())},
        {"stepdown_retries", number(static_cast<double>(ctrl.lastStepdownRetries()))},
        {"vcore_mv", number(static_cast<double>(ctrl.state().vcoreMv))},
        {"pcore_mv", number(static_cast<double>(ctrl.state().pcoreMv))},
        {"ecore_mv", number(static_cast<double>(ctrl.state().ecoreMv))},
        {"ring_mv", number(static_cast<double>(ctrl.state().ringMv))},
        {"ec_1p8_mv", number(static_cast<double>(ctrl.state().ec1p8Mv))},
        {"p_ratio", number(ctrl.state().pRatio)},
        {"e_ratio", number(ctrl.state().eRatio)},
        {"ring_ratio", number(static_cast<double>(ctrl.state().ringRatio))},
        {"memcfg_ops", jsonStringArray(memCfg.ops)}
    };
    appendStatusFields(data, st);
    if (st.error != 0) return emitOpError(out, kD08Command, st.error, "nvl-xoc operation failed", data);
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 5. pm0 (`IntelPm0Monitor`, strictly read-only)
// ===========================================================================

int runPm0(const std::vector<std::string> &args,
           std::ostream &out,
           const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--arl"};
    const std::vector<std::string> keys = {
        "--capture", "--mode", "--cpu", "--cpus", "--fused-ratio", "--fused-vid",
        "--bclk-mhz", "--tcc", "--energy-unit", "--ticks", "--interval-ms"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("pm0", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    std::vector<unsigned> cpus;
    std::vector<CoreDescriptor> cores;
    if (!resolveCpuList(opts, cpus, err) ||
        !buildCoreDescriptors(opts, cpus, cores, err, false, false, false)) {
        return emitUsageError(out, kD08Command, err);
    }

    const bool explicitEnergyUnit = opts.hasValue("--energy-unit");
    double bclkMhz = 100.0;
    double energyUnit = 0.0;
    std::int64_t tcc = 100;
    std::uint64_t ticks = 1u;
    std::uint64_t intervalMs = 200u;
    if (!opts.getDouble("--bclk-mhz", bclkMhz, err, 0.0, 2000.0, false, 100.0) ||
        !opts.getDouble("--energy-unit", energyUnit, err, 0.0, 1.0, false, 0.0) ||
        !opts.getInt64("--tcc", tcc, err, 50, 125, false, 100) ||
        !opts.getUInt64("--ticks", ticks, err, 16u, false, 1u) ||
        !opts.getUInt64("--interval-ms", intervalMs, err, 5000u, false, 200u)) {
        return emitUsageError(out, kD08Command, err);
    }
    if (ticks == 0u) return emitUsageError(out, kD08Command, "--ticks must be >= 1");

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (const int guardRc = requireIntelLiveHostOrEmit(bundle, "pm0", out)) return guardRc;

    IntelPm0Monitor mon;
    IntelPm0StaticSnapshot snap;
    const ActionStatus initSt = mon.init(*bundle.lowLevel, opts.hasFlag("--arl"), snap);
    if (initSt.error != 0) return emitOpError(out, kD08Command, initSt.error, "PM0 init failed");

    const bool useExplicitUnit = (explicitEnergyUnit && energyUnit > 0.0);
    const double tickEnergyUnit = useExplicitUnit ? energyUnit : 0.0;

    IntelPm0TickOutput lastTick;
    for (std::uint64_t t = 0u; t < ticks; ++t) {
        if (intervalMs > 0u) {
            const int drc = bundle.lowLevel->clock().delayUs(
                static_cast<std::uint32_t>(intervalMs * 1000u));
            if (drc != 0) {
                mon.stop();
                return emitOpError(out, kD08Command, drc, "PM0 sampling delay interrupted");
            }
        }
        lastTick = mon.tick(*bundle.lowLevel, cores, bclkMhz, static_cast<int>(tcc),
                            tickEnergyUnit, 0, 0, mode);
        if (lastTick.error != 0) {
            mon.stop();
            return emitOpError(out, kD08Command, lastTick.error, "PM0 tick failed");
        }
    }
    mon.stop();

    const char *energyUnitSource =
        useExplicitUnit
            ? "cli_override"
            : (snap.hasRaplEnergyUnit ? "msr_0x606" : "default_2e-14");

    const Fields data = {
        {"subcommand", quote("pm0")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"read_only", boolean(true)},
        {"poll_interval_ms", number(static_cast<double>(IntelPm0Monitor::kPollIntervalMs))},
        {"sample_interval_ms", number(static_cast<double>(intervalMs))},
        {"measured_dt_ms", number(lastTick.measuredDtSec * 1000.0)},
        {"energy_unit_joules", number(lastTick.energyUnitUsedJoules)},
        {"energy_unit_source", quote(energyUnitSource)},
        {"rapl_esu", number(static_cast<double>(snap.raplEnergyStatusUnits))},
        {"energy_delta_raw", number(static_cast<double>(lastTick.energyDeltaRaw))},
        {"is_arl", boolean(snap.isArl)},
        {"ucode_rev", quote(r9HexString(snap.ucodeRev, 4u))},
        {"fused_1ad", quote(r9HexString(snap.fused1ad, 8u))},
        {"fused_650", quote(r9HexString(snap.fused650, 8u))},
        {"initial_energy_raw", number(static_cast<double>(snap.initialEnergyRaw))},
        {"effective_bclk_mhz", number(lastTick.effectiveBclkMhz)},
        {"package_power_w", number(lastTick.packagePowerW)},
        {"clipping", jsonClipping(lastTick.clipping)},
        {"cores", jsonCoreSamples(lastTick.cores)},
        {"formatted_table", quote(lastTick.formattedTable)}
    };
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 6. pm2 (`IntelPm2Monitor` + workers, strictly read-only)
// ===========================================================================

int runPm2(const std::vector<std::string> &args,
           std::ostream &out,
           const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json"};
    const std::vector<std::string> keys = {
        "--capture", "--mode", "--cpu", "--cpus", "--fused-ratio", "--fused-vid",
        "--bclk-mhz", "--tcc", "--max-ocmb-polls"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("pm2", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    std::vector<unsigned> cpus;
    std::vector<CoreDescriptor> cores;
    if (!resolveCpuList(opts, cpus, err) ||
        !buildCoreDescriptors(opts, cpus, cores, err, false, false, false)) {
        return emitUsageError(out, kD08Command, err);
    }

    double bclkMhz = 100.0;
    std::int64_t tcc = 100;
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;
    if (!opts.getDouble("--bclk-mhz", bclkMhz, err, 0.0, 2000.0, false, 100.0) ||
        !opts.getInt64("--tcc", tcc, err, 50, 125, false, 100) ||
        !opts.getUInt64("--max-ocmb-polls", maxPolls, err, 2000u, false, kDefaultOcmbMaxPolls)) {
        return emitUsageError(out, kD08Command, err);
    }
    if (maxPolls == 0u) return emitUsageError(out, kD08Command, "--max-ocmb-polls must be >= 1");

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (const int guardRc = requireIntelLiveHostOrEmit(bundle, "pm2", out)) return guardRc;

    CliMemCfgSeam memCfg(bundle.lowLevel.get(), &cores);
    IntelPm2Worker w1;
    IntelPm2Worker2 w2;
    IntelPm2Monitor mon;

    const Pm1DoneEvent ev = w1.runOnce(memCfg);
    const Pm2DoneResult pm2Res =
        mon.onPm2Done(*bundle.lowLevel, cores, ev, mode, static_cast<unsigned>(maxPolls));
    if (pm2Res.status.error != 0) {
        mon.close();
        Fields errData = {
            {"subcommand", quote("pm2")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"mode", quote(executionModeName(mode))}
        };
        appendStatusFields(errData, pm2Res.status);
        return emitOpError(out, kD08Command, pm2Res.status.error, "PM2 OCMB poll failed", errData);
    }

    const PmCoreSampleBatch batch = w2.runOnce(*bundle.lowLevel, cores, bclkMhz, static_cast<int>(tcc));
    if (batch.error != 0) {
        mon.close();
        return emitOpError(out, kD08Command, batch.error, "PM2 per-core sampling failed");
    }
    mon.onPm3Done(batch);
    mon.close();

    Fields data = {
        {"subcommand", quote("pm2")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"read_only", boolean(true)},
        {"mode", quote(executionModeName(mode))},
        {"ocmb_max_polls", number(static_cast<double>(maxPolls))},
        {"telemetry_labels", jsonDoubleArray(pm2Res.telemetryLabels)},
        {"ocmb1c_values", jsonHex32Array(pm2Res.ocmb1cValues)},
        {"restretch_count", number(static_cast<double>(mon.restretchCount()))},
        {"clipping", jsonClipping(batch.clipping)},
        {"cores", jsonCoreSamples(batch.cores)}
    };
    appendStatusFields(data, pm2Res.status);
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 7. pm3 (`IntelPm3Monitor` + workers, strictly read-only)
// ===========================================================================

int runPm3(const std::vector<std::string> &args,
           std::ostream &out,
           const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--use-adc", "--live-bclk"};
    const std::vector<std::string> keys = {
        "--capture", "--mode", "--cpu", "--cpus", "--fused-ratio", "--fused-vid", "--phys-id-base",
        "--bclk-mhz", "--tcc", "--motherboard", "--ccd-count", "--ticks",
        "--adc-rail0-mv", "--adc-rail1-mv"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("pm3", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    std::vector<unsigned> cpus;
    std::vector<CoreDescriptor> cores;
    if (!resolveCpuList(opts, cpus, err) ||
        !buildCoreDescriptors(opts, cpus, cores, err, false, false, true)) {
        return emitUsageError(out, kD08Command, err);
    }

    double bclkMhz = 100.0;
    double adcRail0 = 1150.0;
    double adcRail1 = 1150.0;
    std::int64_t tcc = 100;
    std::uint64_t ccdCount = 2u;
    std::uint64_t ticks = 1u;
    if (!opts.getDouble("--bclk-mhz", bclkMhz, err, 0.0, 2000.0, false, 100.0) ||
        !opts.getDouble("--adc-rail0-mv", adcRail0, err, 0.0, 5000.0, false, 1150.0) ||
        !opts.getDouble("--adc-rail1-mv", adcRail1, err, 0.0, 5000.0, false, 1150.0) ||
        !opts.getInt64("--tcc", tcc, err, 50, 125, false, 100) ||
        !opts.getUInt64("--ccd-count", ccdCount, err, 2u, false, 2u) ||
        !opts.getUInt64("--ticks", ticks, err, 30u, false, 1u)) {
        return emitUsageError(out, kD08Command, err);
    }
    if (ccdCount == 0u || ticks == 0u) {
        return emitUsageError(out, kD08Command, "--ccd-count and --ticks must be >= 1");
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (const int guardRc = requireIntelLiveHostOrEmit(bundle, "pm3", out)) return guardRc;

    CliPlatformEnv env(opts.getString("--motherboard"));
    CliMemCfgSeam memCfg(bundle.lowLevel.get(), &cores, adcRail0, adcRail1);
    IntelPm3Worker w1;
    IntelPm3Worker2 w2;
    IntelPm3Monitor mon;

    const Pm3InitResult initRes = mon.init(*bundle.lowLevel, cores, env, opts.hasFlag("--use-adc"));
    if (initRes.status.error != 0) {
        return emitOpError(out, kD08Command, initRes.status.error, "PM3 init failed");
    }

    Pm3DoneResult lastDone;
    PmCoreSampleBatch lastBatch;
    for (std::uint64_t t = 0u; t < ticks; ++t) {
        const Pm1DoneEvent ev = w1.runOnce(memCfg);
        lastDone = mon.onPm2Done(*bundle.lowLevel, cores, ev, &memCfg,
                                 static_cast<unsigned>(ccdCount), mode);
        if (lastDone.status.error != 0) {
            mon.close();
            return emitOpError(out, kD08Command, lastDone.status.error, "PM3 tick failed");
        }
        lastBatch = w2.runOnce(*bundle.lowLevel, cores, bclkMhz, static_cast<int>(tcc),
                               &memCfg, mon.usingAdcReader(), mode);
        if (lastBatch.error != 0) {
            mon.close();
            return emitOpError(out, kD08Command, lastBatch.error, "PM3 worker2 sampling failed");
        }
        mon.onPm3Done(lastBatch);
    }
    mon.close();

    Fields data = {
        {"subcommand", quote("pm3")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"read_only", boolean(true)},
        {"mode", quote(executionModeName(mode))},
        {"pll_fast_path_flag", quote(r9HexString(initRes.pllFastPathFlag, 2u))},
        {"uses_msr196_fast_path", boolean(mon.usesMsr196FastPath())},
        {"adc_prompt_shown", boolean(initRes.adcPromptShown)},
        {"using_adc_reader", boolean(mon.usingAdcReader())},
        {"ticks_executed", number(static_cast<double>(mon.tickCount()))},
        {"polled_ocmb1c_last_tick", boolean(lastDone.polledOcmb1cThisTick)},
        {"ocmb1c_cap", number(static_cast<double>(IntelPm3Monitor::kOcmb1cMaxPolls))},
        {"ocmb1c_values", jsonHex32Array(lastDone.ocmb1cValues)},
        {"telemetry_labels", jsonDoubleArray(lastDone.telemetryLabels)},
        {"clipping", jsonClipping(lastBatch.clipping)},
        {"cores", jsonCoreSamples(lastBatch.cores)}
    };
    appendStatusFields(data, lastDone.status);
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 8. perfbias (`IntelPerfBiasTool`, `ArlPerfBiasTool`, `GnrSpPerfBiasTool`)
// ===========================================================================

bool parseArlPreset(const std::string &raw, ArlPerfBiasPreset &out) {
    const std::string t = toLowerAscii(trimAscii(raw));
    if (t == "0" || t == "gb" || t == "gb-bias") { out = ArlPerfBiasPreset::GbBias; return true; }
    if (t == "1" || t == "r23" || t == "r23-cb") { out = ArlPerfBiasPreset::R23CbBias; return true; }
    if (t == "2" || t == "3dmark" || t == "3d-mark") { out = ArlPerfBiasPreset::ThreeDMark; return true; }
    if (t == "3" || t == "ycruncher-1b" || t == "y1b") { out = ArlPerfBiasPreset::YCruncher1B; return true; }
    if (t == "4" || t == "ycruncher-2.5b" || t == "y2.5b") { out = ArlPerfBiasPreset::YCruncher2_5B; return true; }
    if (t == "5" || t == "r24" || t == "r24-cb") { out = ArlPerfBiasPreset::R24CbBias; return true; }
    if (t == "6" || t == "7zip") { out = ArlPerfBiasPreset::SevenZip; return true; }
    if (t == "7" || t == "default") { out = ArlPerfBiasPreset::Default; return true; }
    return false;
}

bool parseGnrSpPreset(const std::string &raw, GnrSpPerfBiasPreset &out) {
    const std::string t = toLowerAscii(trimAscii(raw));
    if (t == "0" || t == "gb" || t == "gb-bias") { out = GnrSpPerfBiasPreset::GbBias; return true; }
    if (t == "1" || t == "cb" || t == "cb-bias" || t == "r23") { out = GnrSpPerfBiasPreset::CbBias; return true; }
    if (t == "2" || t == "ycruncher-1b" || t == "y1b") { out = GnrSpPerfBiasPreset::YCruncher1B; return true; }
    if (t == "3" || t == "ycruncher-2.5b" || t == "y2.5b") { out = GnrSpPerfBiasPreset::YCruncher2_5B; return true; }
    if (t == "4" || t == "gpupi" || t == "gpu-pi") { out = GnrSpPerfBiasPreset::GpuPi; return true; }
    if (t == "5" || t == "3dmark" || t == "3d-mark") { out = GnrSpPerfBiasPreset::ThreeDMark; return true; }
    if (t == "6" || t == "7zip") { out = GnrSpPerfBiasPreset::SevenZip; return true; }
    if (t == "7" || t == "default") { out = GnrSpPerfBiasPreset::Default; return true; }
    return false;
}

int runPerfBias(const std::vector<std::string> &args,
                std::ostream &out,
                const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--family", "--preset", "--enable", "--mode",
        "--cpu", "--cpus", "--ecpus", "--fused-ratio", "--fused-vid", "--phys-id-base"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("perfbias", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "read")));
    const std::string family = toLowerAscii(trimAscii(opts.getString("--family", "intel")));
    if (op != "read" && op != "apply") {
        return emitUsageError(out, kD08Command, "Unknown perfbias --op (expected read or apply): " + op);
    }
    if (family != "intel" && family != "arl" && family != "gnr-sp") {
        return emitUsageError(out, kD08Command, "Unknown perfbias --family (expected intel, arl, or gnr-sp): " + family);
    }

    std::vector<unsigned> cpus;
    std::vector<CoreDescriptor> cores;
    if (!resolveCpuList(opts, cpus, err) ||
        !buildCoreDescriptors(opts, cpus, cores, err, true, false, false)) {
        return emitUsageError(out, kD08Command, err);
    }

    bool intelEnable = true;
    ArlPerfBiasPreset arlPreset = ArlPerfBiasPreset::Default;
    GnrSpPerfBiasPreset gnrPreset = GnrSpPerfBiasPreset::Default;

    if (family == "intel") {
        if (opts.hasValue("--enable")) {
            if (!opts.getBool("--enable", intelEnable, err, false, true)) {
                return emitUsageError(out, kD08Command, err);
            }
        } else if (opts.hasValue("--preset")) {
            const std::string p = toLowerAscii(trimAscii(opts.getString("--preset")));
            if (p == "enable" || p == "gb" || p == "on" || p == "1") intelEnable = true;
            else if (p == "disable" || p == "default" || p == "off" || p == "0") intelEnable = false;
            else return emitUsageError(out, kD08Command, "Invalid intel perfbias --preset: " + p);
        }
    } else if (family == "arl") {
        if (opts.hasValue("--preset")) {
            if (!parseArlPreset(opts.getString("--preset"), arlPreset)) {
                return emitUsageError(out, kD08Command, "Invalid ARL perfbias --preset: " + opts.getString("--preset"));
            }
        }
    } else if (family == "gnr-sp") {
        if (opts.hasValue("--preset")) {
            if (!parseGnrSpPreset(opts.getString("--preset"), gnrPreset)) {
                return emitUsageError(out, kD08Command, "Invalid GNR-SP perfbias --preset: " + opts.getString("--preset"));
            }
        }
    }

    if (op == "apply") {
        if (r9RequireApplyFlag(opts, "perfbias " + family + " apply", err) != 0) {
            return emitUsageError(out, kD08Command, err);
        }
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (family == "gnr-sp") {
        if (const int guardRc = requireIntelLiveGenOrEmit(bundle, kIntelGenGnr, "perfbias", "GNR-SP", out)) {
            return guardRc;
        }
    } else {
        if (const int guardRc = requireIntelLiveHostOrEmit(bundle, "perfbias", out)) return guardRc;
    }

    if (op == "read") {
        if (family == "intel") {
            bool enabled = false;
            const int rc = IntelPerfBiasTool::isEnabled(*bundle.lowLevel, cpus[0], enabled);
            if (rc != 0) return emitOpError(out, kD08Command, rc, "Failed to read MSR 0x48");
            const Fields data = {
                {"subcommand", quote("perfbias")},
                {"op", quote("read")},
                {"family", quote("intel")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"cpu", number(static_cast<double>(cpus[0]))},
                {"enabled", boolean(enabled)},
                {"msr_0x48_bit1", number(enabled ? 1.0 : 0.0)}
            };
            return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
        }
        if (family == "arl") {
            std::uint64_t specCtrl = 0ULL;
            std::uint64_t prefetchCtrl = 0ULL;
            const int rc1 = bundle.lowLevel->msrRead(cpus[0], kMsrSpecCtrl, specCtrl);
            if (rc1 != 0) return emitOpError(out, kD08Command, rc1, "Failed to read MSR 0x48");
            const int rc2 = bundle.lowLevel->msrRead(cpus[0], kMsrPrefetchCtrl, prefetchCtrl);
            if (rc2 != 0) return emitOpError(out, kD08Command, rc2, "Failed to read MSR 0x1A4");

            std::vector<std::string> presets;
            for (int i = 0; i < 8; ++i) {
                presets.push_back(quote(ArlPerfBiasTool::presetLabel(static_cast<ArlPerfBiasPreset>(i))));
            }
            const Fields data = {
                {"subcommand", quote("perfbias")},
                {"op", quote("read")},
                {"family", quote("arl")},
                {"offline", boolean(false)},
                {"hardware_accessed", boolean(true)},
                {"cpu", number(static_cast<double>(cpus[0]))},
                {"selected_preset", quote(ArlPerfBiasTool::presetLabel(arlPreset))},
                {"msr_spec_ctrl", quote(r9HexString(specCtrl, 8u))},
                {"msr_prefetch_ctrl", quote(r9HexString(prefetchCtrl, 8u))},
                {"presets", array(presets)}
            };
            return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
        }

        // family == "gnr-sp"
        std::uint64_t v6d = 0ULL;
        std::uint64_t vcd = 0ULL;
        std::uint64_t v1a9 = 0ULL;
        int rc = bundle.lowLevel->msrRead(cpus[0], kMsrGnrBias0x6d, v6d);
        if (rc != 0) return emitOpError(out, kD08Command, rc, "Failed to read MSR 0x6D");
        rc = bundle.lowLevel->msrRead(cpus[0], kMsrGnrBias0xcd, vcd);
        if (rc != 0) return emitOpError(out, kD08Command, rc, "Failed to read MSR 0xCD");
        rc = bundle.lowLevel->msrRead(cpus[0], kMsrGnrBias0x1a9, v1a9);
        if (rc != 0) return emitOpError(out, kD08Command, rc, "Failed to read MSR 0x1A9");

        const std::vector<MsrWriteSpec> table = GnrSpPerfBiasTool::presetMsrTable(gnrPreset);
        std::vector<std::string> tableItems;
        for (std::size_t i = 0; i < table.size(); ++i) {
            tableItems.push_back(object({
                {"msr", quote(r9HexString(table[i].msr))},
                {"value", quote(r9HexString(table[i].value, 8u))}
            }));
        }
        const Fields data = {
            {"subcommand", quote("perfbias")},
            {"op", quote("read")},
            {"family", quote("gnr-sp")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"cpu", number(static_cast<double>(cpus[0]))},
            {"selected_preset", quote(GnrSpPerfBiasTool::presetLabel(gnrPreset))},
            {"msr_0x6d", quote(r9HexString(v6d, 8u))},
            {"msr_0xcd", quote(r9HexString(vcd, 8u))},
            {"msr_0x1a9", quote(r9HexString(v1a9, 8u))},
            {"preset_msr_table", array(tableItems)}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    ActionStatus st;
    std::string label;
    if (family == "intel") {
        st = IntelPerfBiasTool::apply(*bundle.lowLevel, cpus, intelEnable);
        label = intelEnable ? "enabled" : "disabled";
    } else if (family == "arl") {
        st = ArlPerfBiasTool::apply(*bundle.lowLevel, cores, arlPreset);
        label = ArlPerfBiasTool::presetLabel(arlPreset);
    } else {
        st = GnrSpPerfBiasTool::apply(*bundle.lowLevel, cpus, gnrPreset, nullptr, mode);
        label = GnrSpPerfBiasTool::presetLabel(gnrPreset);
    }

    Fields data = {
        {"subcommand", quote("perfbias")},
        {"op", quote("apply")},
        {"family", quote(family)},
        {"preset", quote(label)},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(st.error == 0)},
        {"cpu_count", number(static_cast<double>(cpus.size()))}
    };
    appendStatusFields(data, st);
    if (st.error != 0) return emitOpError(out, kD08Command, st.error, "perfbias apply failed", data);
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 9. arc-oc (`ArcOcTool` + lazy OS IGCL / LinuxStubIgclAdapter)
// ===========================================================================

int runArcOc(const std::vector<std::string> &args,
             std::ostream &out,
             const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--use-lock"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode",
        "--freq-offset", "--volt-offset", "--lock-freq", "--lock-volt",
        "--power-limit", "--temp-limit"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("arc-oc", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "status")));
    if (op != "status" && op != "refresh" && op != "apply") {
        return emitUsageError(out, kD08Command, "Unknown arc-oc --op (expected status, refresh, or apply): " + op);
    }

    ArcOcApplyRequest req;
    if (!opts.getDouble("--freq-offset", req.freqOffsetMhz, err, -2000.0, 2000.0, false, 0.0) ||
        !opts.getDouble("--volt-offset", req.voltOffsetV, err, -1.0, 1.0, false, 0.0) ||
        !opts.getDouble("--lock-freq", req.lockFreqMhz, err, 0.0, 6000.0, false, 0.0) ||
        !opts.getDouble("--lock-volt", req.lockVoltV, err, 0.0, 2.0, false, 0.0) ||
        !opts.getDouble("--power-limit", req.powerLimitW, err, 0.0, 1000.0, false, 0.0) ||
        !opts.getDouble("--temp-limit", req.tempLimitC, err, 0.0, 150.0, false, 0.0)) {
        return emitUsageError(out, kD08Command, err);
    }
    req.useLock = opts.hasFlag("--use-lock");

    if (op == "apply") {
        if (r9RequireApplyFlag(opts, "arc-oc apply", err) != 0) {
            return emitUsageError(out, kD08Command, err);
        }
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    lazyHw.attachOsDevicesOnly(bundle);

    std::unique_ptr<IgclAdapter> adapter;
    if (bundle.igcl) {
        adapter.reset(new CliIgclOcAdapter(bundle.igcl.get()));
    } else {
        adapter.reset(new LinuxStubIgclAdapter());
    }

    ArcOcTool tool;
    const ActionStatus initSt = tool.init(*adapter, mode);
    if (initSt.error != 0) {
        Fields data = {
            {"subcommand", quote("arc-oc")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"mode", quote(executionModeName(mode))},
            {"initialized", boolean(tool.initialized())},
            {"adapter_count", number(static_cast<double>(tool.adapterCount()))},
            {"igcl_result", quote(r9HexString(tool.lastIgclResult(), 4u))},
            {"fatal_exit_requested", boolean(initSt.fatalExitRequested)},
            {"q01_exit_avoided", boolean(true)}
        };
        appendStatusFields(data, initSt);
        return emitOpError(out, kD08Command, initSt.error, "No Intel Arc IGCL device available", data);
    }

    if (op == "status" || op == "refresh") {
        std::string summary;
        const ActionStatus rf = tool.refresh(*adapter, summary);
        const IgclOcState stNow = tool.state();
        tool.close(*adapter);
        Fields data = {
            {"subcommand", quote("arc-oc")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"mode", quote(executionModeName(mode))},
            {"adapter_count", number(static_cast<double>(tool.adapterCount()))},
            {"igcl_result", quote(r9HexString(tool.lastIgclResult(), 4u))},
            {"summary", quote(summary)},
            {"freq_offset_mhz", number(stNow.freqOffsetMhz)},
            {"volt_offset_v", number(stNow.voltOffsetV)},
            {"lock_freq_mhz", number(stNow.lockFreqMhz)},
            {"lock_volt_v", number(stNow.lockVoltV)},
            {"power_limit_w", number(stNow.powerLimitW)},
            {"temp_limit_c", number(stNow.tempLimitC)},
            {"fatal_exit_requested", boolean(false)}
        };
        appendStatusFields(data, rf);
        if (rf.error != 0) return emitOpError(out, kD08Command, rf.error, "arc-oc refresh failed", data);
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    const ActionStatus applySt = tool.apply(*adapter, req, mode);
    const IgclOcState applied = tool.state();
    tool.close(*adapter);
    Fields data = {
        {"subcommand", quote("arc-oc")},
        {"op", quote("apply")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(applySt.error == 0)},
        {"mode", quote(executionModeName(mode))},
        {"igcl_result", quote(r9HexString(tool.lastIgclResult(), 4u))},
        {"lock_volt_mv_scaled", number(applied.lockVoltMvScaled)},
        {"power_limit_mw_scaled", number(applied.powerLimitMwScaled)},
        {"fatal_exit_requested", boolean(false)}
    };
    appendStatusFields(data, applySt);
    if (applySt.error != 0) return emitOpError(out, kD08Command, applySt.error, "arc-oc apply failed", data);
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 10. hgs (`IntelHgsTool`)
// ===========================================================================

int runHgs(const std::vector<std::string> &args,
           std::ostream &out,
           const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--perf-no-override", "--ee-no-override"
    };
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode", "--row", "--class",
        "--perf", "--ee", "--max-ocmb-polls"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("hgs", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "probe")));
    if (op != "probe" && op != "read" && op != "write") {
        return emitUsageError(out, kD08Command, "Unknown hgs --op (expected probe, read, or write): " + op);
    }

    const std::int64_t minRow = (op == "probe") ? -1 : 0;
    const std::int64_t defRow = (op == "probe") ? -1 : 0;
    std::int64_t row = defRow;
    std::uint64_t cls = 0u;
    std::uint64_t perfVal = 0u;
    std::uint64_t eeVal = 0u;
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;

    if (!opts.getInt64("--row", row, err, minRow, static_cast<std::int64_t>(IntelHgsTool::kMaxRows) - 1, false, defRow) ||
        !opts.getUInt64("--class", cls, err, IntelHgsTool::kMaxClasses - 1u, false, 0u) ||
        !opts.getUInt64("--perf", perfVal, err, 255u, false, 0u) ||
        !opts.getUInt64("--ee", eeVal, err, 255u, false, 0u) ||
        !opts.getUInt64("--max-ocmb-polls", maxPolls, err, 2000u, false, kDefaultOcmbMaxPolls)) {
        return emitUsageError(out, kD08Command, err);
    }
    if (maxPolls == 0u) return emitUsageError(out, kD08Command, "--max-ocmb-polls must be >= 1");

    const bool perfNoOv = opts.hasFlag("--perf-no-override");
    const bool eeNoOv = opts.hasFlag("--ee-no-override");
    if (op == "write") {
        if (!opts.hasValue("--perf") && !perfNoOv && !opts.hasValue("--ee") && !eeNoOv) {
            return emitUsageError(out, kD08Command,
                                  "hgs write requires --perf/--ee or --perf-no-override/--ee-no-override");
        }
        if (r9RequireApplyFlag(opts, "hgs write", err) != 0) {
            return emitUsageError(out, kD08Command, err);
        }
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (const int guardRc = requireIntelLiveHostOrEmit(bundle, "hgs", out)) return guardRc;

    if (op == "probe") {
        bool supported = false;
        const ActionStatus st = IntelHgsTool::probeSupport(
            *bundle.lowLevel, static_cast<int>(row), supported, mode, static_cast<unsigned>(maxPolls));
        Fields data = {
            {"subcommand", quote("hgs")},
            {"op", quote("probe")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"mode", quote(executionModeName(mode))},
            {"row", number(static_cast<double>(row))},
            {"supported", boolean(supported)}
        };
        appendStatusFields(data, st);
        if (st.error != 0) return emitOpError(out, kD08Command, st.error, "HGS probe failed", data);
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    if (op == "read") {
        HgsRowValue val;
        const ActionStatus st = IntelHgsTool::readRow(
            *bundle.lowLevel, static_cast<std::uint8_t>(row), static_cast<std::uint8_t>(cls),
            val, mode, static_cast<unsigned>(maxPolls));
        Fields data = {
            {"subcommand", quote("hgs")},
            {"op", quote("read")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"mode", quote(executionModeName(mode))},
            {"row", number(static_cast<double>(val.row))},
            {"class", number(static_cast<double>(val.cls))},
            {"perf_raw", number(static_cast<double>(val.perfRaw))},
            {"ee_raw", number(static_cast<double>(val.eeRaw))},
            {"perf_override_active", boolean(val.perfOverrideActive)},
            {"ee_override_active", boolean(val.eeOverrideActive)}
        };
        appendStatusFields(data, st);
        if (st.error != 0) return emitOpError(out, kD08Command, st.error, "HGS read failed", data);
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    HgsRowWrite req;
    req.row = static_cast<std::uint8_t>(row);
    req.cls = static_cast<std::uint8_t>(cls);
    req.perfValue = static_cast<std::uint8_t>(perfVal);
    req.eeValue = static_cast<std::uint8_t>(eeVal);
    req.perfNoOverride = perfNoOv;
    req.eeNoOverride = eeNoOv;
    const ActionStatus st = IntelHgsTool::writeRow(
        *bundle.lowLevel, req, mode, static_cast<unsigned>(maxPolls));

    Fields data = {
        {"subcommand", quote("hgs")},
        {"op", quote("write")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(st.error == 0)},
        {"mode", quote(executionModeName(mode))},
        {"row", number(static_cast<double>(req.row))},
        {"class", number(static_cast<double>(req.cls))},
        {"perf_value", number(static_cast<double>(req.perfValue))},
        {"ee_value", number(static_cast<double>(req.eeValue))},
        {"perf_no_override", boolean(req.perfNoOverride)},
        {"ee_no_override", boolean(req.eeNoOverride)}
    };
    appendStatusFields(data, st);
    if (st.error != 0) return emitOpError(out, kD08Command, st.error, "HGS write failed", data);
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 11. perf-metrics (`IntelPerfMetricTool`)
// ===========================================================================

int runPerfMetrics(const std::vector<std::string> &args,
                   std::ostream &out,
                   const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {"--json", "--apply", "--clear-after"};
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode", "--cpu", "--cpus", "--samples"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("perf-metrics", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "sample")));
    if (op != "sample" && op != "status" && op != "enable" && op != "disable") {
        return emitUsageError(out, kD08Command,
                              "Unknown perf-metrics --op (expected sample, status, enable, or disable): " + op);
    }

    std::vector<unsigned> cpus;
    if (!resolveCpuList(opts, cpus, err)) return emitUsageError(out, kD08Command, err);

    std::uint64_t samples = 1u;
    if (!opts.getUInt64("--samples", samples, err, 16u, false, 1u)) {
        return emitUsageError(out, kD08Command, err);
    }
    if (samples == 0u) return emitUsageError(out, kD08Command, "--samples must be >= 1");

    if (op == "enable" || op == "disable") {
        if (r9RequireApplyFlag(opts, "perf-metrics " + op, err) != 0) {
            return emitUsageError(out, kD08Command, err);
        }
    }

    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (const int guardRc = requireIntelLiveHostOrEmit(bundle, "perf-metrics", out)) return guardRc;

    IntelPerfMetricTool tool;
    if (op == "status") {
        bool avail = false;
        const int rc = IntelPerfMetricTool::isAvailable(*bundle.lowLevel, avail);
        if (rc != 0) return emitOpError(out, kD08Command, rc, "Failed to read MSR 0x345");
        const Fields data = {
            {"subcommand", quote("perf-metrics")},
            {"op", quote("status")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"read_only", boolean(true)},
            {"available", boolean(avail)},
            {"poll_interval_ms", number(static_cast<double>(IntelPerfMetricTool::kPollIntervalMs))}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    if (op == "enable" || op == "disable") {
        const ActionStatus st = (op == "enable")
            ? tool.enableCounters(*bundle.lowLevel, cpus)
            : tool.disableCounters(*bundle.lowLevel, cpus);
        Fields data = {
            {"subcommand", quote("perf-metrics")},
            {"op", quote(op)},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(st.error == 0)},
            {"cpu_count", number(static_cast<double>(cpus.size()))}
        };
        appendStatusFields(data, st);
        if (st.error != 0) return emitOpError(out, kD08Command, st.error, "perf-metrics counter control failed", data);
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    bool avail = false;
    (void)IntelPerfMetricTool::isAvailable(*bundle.lowLevel, avail);

    PerfMetricSnapshot snap;
    for (std::uint64_t s = 0u; s < samples; ++s) {
        snap = tool.sample(*bundle.lowLevel, cpus, mode);
        if (snap.status.error != 0) {
            return emitOpError(out, kD08Command, snap.status.error, "perf-metrics sample failed");
        }
    }

    unsigned countAfterClear = snap.sampleCount;
    if (opts.hasFlag("--clear-after")) {
        const ActionStatus cst = tool.clearStats(mode);
        for (std::size_t q = 0; q < cst.quirksTriggered.size(); ++q) {
            snap.status.addQuirk(cst.quirksTriggered[q].c_str());
        }
        countAfterClear = tool.sampleCount();
    }

    std::vector<std::string> headers;
    std::vector<double> overall;
    std::vector<double> minVals;
    std::vector<double> maxVals;
    headers.reserve(8u);
    overall.reserve(8u);
    minVals.reserve(8u);
    maxVals.reserve(8u);
    for (std::size_t i = 0; i < 8u; ++i) {
        headers.push_back(snap.columnHeaders[i]);
        overall.push_back(snap.overallValues[i]);
        minVals.push_back(snap.minValues[i]);
        maxVals.push_back(snap.maxValues[i]);
    }

    std::vector<std::string> threadItems;
    threadItems.reserve(snap.threads.size());
    for (std::size_t i = 0; i < snap.threads.size(); ++i) {
        const PerfMetricThreadSample &ts = snap.threads[i];
        std::vector<std::uint8_t> rawVec(ts.rawBytes.begin(), ts.rawBytes.end());
        std::vector<double> pctVec(ts.normalizedPct.begin(), ts.normalizedPct.end());
        threadItems.push_back(object({
            {"cpu", number(static_cast<double>(ts.cpuIndex))},
            {"raw_bytes", jsonUintArray(rawVec)},
            {"normalized_pct", jsonDoubleArray(pctVec)}
        }));
    }

    Fields data = {
        {"subcommand", quote("perf-metrics")},
        {"op", quote("sample")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"read_only", boolean(true)},
        {"mode", quote(executionModeName(mode))},
        {"available", boolean(avail)},
        {"sample_count", number(static_cast<double>(snap.sampleCount))},
        {"sample_count_after_clear", number(static_cast<double>(countAfterClear))},
        {"headers", jsonStringArray(headers)},
        {"overall", jsonDoubleArray(overall)},
        {"min", jsonDoubleArray(minVals)},
        {"max", jsonDoubleArray(maxVals)},
        {"threads", array(threadItems)}
    };
    appendStatusFields(data, snap.status);
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

// ===========================================================================
// 12. hedt-tools (`IntelHedtWindowTool`, `FreqValidTool`, `IntelReportUiTool`,
//                 `evaluateS04bMainWindowLaunch`)
// ===========================================================================

int runHedtTools(const std::vector<std::string> &args,
                 std::ostream &out,
                 const BackendFactory &factory) {
    R9CliOptions opts;
    std::string err;
    const std::vector<std::string> flags = {
        "--json", "--apply", "--gnr-sp", "--hybrid", "--restore-ring-downbin", "--no-restore",
        "--is-amd", "--is-nvl", "--is-gnr-sp", "--is-arl", "--is-hedt"
    };
    const std::vector<std::string> keys = {
        "--capture", "--op", "--mode", "--cpu", "--cpus", "--fused-ratio", "--fused-vid", "--fused-vids",
        "--target-mv", "--skew-mode", "--base-ratio", "--pct-worst",
        "--target-cpu", "--validation-ratio", "--target-window",
        "--cpu-brand", "--motherboard", "--vr-volt-limit-mv", "--save-path",
        "--pl1-maxed", "--pl2-maxed", "--tau-maxed", "--iccmax-disabled", "--iccmax-maxed",
        "--hw-guided-sch", "--rth-disabled", "--dynamic-mem", "--vr-iccmax-maxed",
        "--vr-fast-iccmax-maxed", "--vr-tdc-enabled", "--ppp-override", "--ee-turbo-disabled",
        "--ring-ee-disabled", "--ia-cep-disabled",
        "--action", "--max-ocmb-polls"
    };
    if (opts.parse(args, 2u, flags, keys, err) != 0) return emitUsageError(out, kD08Command, err);
    if (!opts.positionals().empty()) {
        return emitUsageError(out, kD08Command, "Unexpected positional argument: " + opts.positionals().front());
    }
    if (opts.hasValue("--capture")) return runOfflineCapture("hedt-tools", opts, out);

    ExecutionMode mode = ExecutionMode::SafeHardwareWrite;
    if (!parseExecutionModeOpt(opts, mode, err)) return emitUsageError(out, kD08Command, err);

    const std::string op = toLowerAscii(trimAscii(opts.getString("--op", "report")));
    const bool isWrite = (op == "voltage-skew" || op == "ratio-skew" || op == "freq-valid");
    if (op != "report" && op != "launch-audit" && op != "hotkey-loop" && !isWrite) {
        return emitUsageError(out, kD08Command, "Unknown hedt-tools --op: " + op);
    }

    std::vector<unsigned> cpus;
    std::vector<CoreDescriptor> cores;
    if (!resolveCpuList(opts, cpus, err) ||
        !buildCoreDescriptors(opts, cpus, cores, err, false, true, false)) {
        return emitUsageError(out, kD08Command, err);
    }

    double targetMv = 1200.0;
    std::string skewModeStr = toLowerAscii(trimAscii(opts.getString("--skew-mode", "normal")));
    std::uint64_t baseRatio = 48u;
    std::int64_t pctWorst = 25;
    std::uint64_t targetCpu = cpus[0];
    std::uint64_t validationRatio = 60u;
    std::uint64_t maxPolls = kDefaultOcmbMaxPolls;

    if (!opts.getDouble("--target-mv", targetMv, err, 0.0, 5000.0, op == "voltage-skew", 1200.0) ||
        !opts.getUInt64("--base-ratio", baseRatio, err, 120u, op == "ratio-skew", 48u) ||
        !opts.getInt64("--pct-worst", pctWorst, err, 0, 100, false, 25) ||
        !opts.getUInt64("--target-cpu", targetCpu, err, 1023u, false, cpus[0]) ||
        !opts.getUInt64("--validation-ratio", validationRatio, err, 120u, false, 60u) ||
        !opts.getUInt64("--max-ocmb-polls", maxPolls, err, 2000u, false, kDefaultOcmbMaxPolls)) {
        return emitUsageError(out, kD08Command, err);
    }
    if (skewModeStr != "normal" && skewModeStr != "conservative") {
        return emitUsageError(out, kD08Command, "Invalid --skew-mode (expected normal or conservative): " + skewModeStr);
    }
    if (maxPolls == 0u) return emitUsageError(out, kD08Command, "--max-ocmb-polls must be >= 1");

    if (op == "launch-audit" && !opts.hasValue("--action")) {
        return emitUsageError(out, kD08Command, "hedt-tools launch-audit requires --action");
    }

    if (isWrite) {
        if (r9RequireApplyFlag(opts, "hedt-tools " + op, err) != 0) {
            return emitUsageError(out, kD08Command, err);
        }
    }

    if (op == "hotkey-loop") {
        const ActionStatus st = IntelHedtWindowTool::startHotkeyLoop(opts.hasFlag("--is-hedt"), mode);
        Fields data = {
            {"subcommand", quote("hedt-tools")},
            {"op", quote("hotkey-loop")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"mode", quote(executionModeName(mode))}
        };
        appendStatusFields(data, st);
        if (st.error != 0) return emitOpError(out, kD08Command, st.error, "Hotkey loop not supported on Linux", data);
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    if (op == "report") {
        CliPlatformEnv env(opts.getString("--motherboard"), opts.getString("--cpu-brand"));
        IntelReportInputs ri;
        ri.cpuBrand = env.cpuBrandString();
        ri.motherboard = env.motherboardName();
        ri.isGnrSp = opts.hasFlag("--gnr-sp");
        std::int64_t vrVoltLimit = 1720;
        if (!opts.getInt64("--vr-volt-limit-mv", vrVoltLimit, err, 0, 5000, false, 1720) ||
            !opts.getBool("--pl1-maxed", ri.pl1Maxed, err, false, true) ||
            !opts.getBool("--pl2-maxed", ri.pl2Maxed, err, false, true) ||
            !opts.getBool("--tau-maxed", ri.tauMaxed, err, false, true) ||
            !opts.getBool("--iccmax-disabled", ri.iccmaxDisabled, err, false, true) ||
            !opts.getBool("--iccmax-maxed", ri.iccmaxMaxed, err, false, true) ||
            !opts.getBool("--hw-guided-sch", ri.hwGuidedSchEnabled, err, false, true) ||
            !opts.getBool("--rth-disabled", ri.rthDisabled, err, false, true) ||
            !opts.getBool("--dynamic-mem", ri.dynamicMemEnabled, err, false, true) ||
            !opts.getBool("--vr-iccmax-maxed", ri.vrIccmaxMaxed, err, false, true) ||
            !opts.getBool("--vr-fast-iccmax-maxed", ri.vrFastIccmaxMaxed, err, false, true) ||
            !opts.getBool("--vr-tdc-enabled", ri.vrTdcEnabled, err, false, false) ||
            !opts.getBool("--ppp-override", ri.pppOverride, err, false, true) ||
            !opts.getBool("--ee-turbo-disabled", ri.eeTurboDisabled, err, false, true) ||
            !opts.getBool("--ring-ee-disabled", ri.ringEeDisabled, err, false, true) ||
            !opts.getBool("--ia-cep-disabled", ri.iaCepDisabled, err, false, true)) {
            return emitUsageError(out, kD08Command, err);
        }
        ri.vrVoltLimitMv = static_cast<int>(vrVoltLimit);

        CliMemCfgSeam offlineMemCfg(nullptr, &cores);
        const IntelReportOutput rep = IntelReportUiTool::generateReport(
            ri, ri.isGnrSp ? &offlineMemCfg : nullptr);
        if (rep.status.error != 0) {
            return emitOpError(out, kD08Command, rep.status.error, "Report generation failed");
        }

        std::string savedPath;
        if (opts.hasValue("--save-path")) {
            CliFileProfileStore store;
            savedPath = opts.getString("--save-path");
            const ActionStatus saveSt =
                IntelReportUiTool::saveReport(store, rep.fullReportText, savedPath, mode);
            if (saveSt.error != 0) {
                return emitOpError(out, kD08Command, saveSt.error, "Failed to save report");
            }
        }

        const Fields data = {
            {"subcommand", quote("hedt-tools")},
            {"op", quote("report")},
            {"offline", boolean(true)},
            {"hardware_accessed", boolean(false)},
            {"cpu_brand", quote(ri.cpuBrand)},
            {"motherboard", quote(ri.motherboard)},
            {"is_gnr_sp", boolean(ri.isGnrSp)},
            {"concern_count", number(static_cast<double>(rep.concerns.size()))},
            {"concerns", jsonStringArray(rep.concerns)},
            {"gnr_sections", jsonStringArray(rep.gnrSectionNames)},
            {"saved_path", quote(savedPath)},
            {"report_text", quote(rep.fullReportText)}
        };
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    if (op == "launch-audit") {
        S04bLaunchContext ctx;
        ctx.isAmd = opts.hasFlag("--is-amd");
        ctx.isNvl = opts.hasFlag("--is-nvl");
        ctx.isGnrSp = opts.hasFlag("--is-gnr-sp");
        ctx.isArl = opts.hasFlag("--is-arl");
        const std::string actionName = opts.getString("--action");
        const bool needsLiveProbe =
            !ctx.isAmd && (actionName == "HGS" || actionName == "Perf_Metrics");

        R9CliLazyHardware lazyHw(factory);
        R9LiveTransportBundle bundle;
        R8LowLevelBus *busPtr = nullptr;
        std::string detectedVendor;
        bool nonIntelAutoDetected = false;
        if (needsLiveProbe) {
            const int acqRc = lazyHw.acquire(bundle, &err);
            if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
            const int vendorRc = r9RequireIntelLiveHost(bundle, &detectedVendor);
            if (vendorRc != 0) {
                nonIntelAutoDetected = true;
                ctx.isAmd = true;
                const std::string refusalMsg = detectedVendor.empty()
                    ? std::string("Intel-only command refused on non-Intel host")
                    : ("Intel-only command refused on non-Intel host (" + detectedVendor + ")");
                const Fields data = {
                    {"subcommand", quote("hedt-tools")},
                    {"op", quote("launch-audit")},
                    {"offline", boolean(false)},
                    {"hardware_accessed", boolean(false)},
                    {"action", quote(actionName)},
                    {"allowed", boolean(false)},
                    {"hidden_tier2", boolean(false)},
                    {"target_panel", quote("")},
                    {"warning_title", quote("Error")},
                    {"warning_body", quote(refusalMsg)},
                    {"cpu_vendor", quote(detectedVendor)},
                    {"non_intel_auto_detected", boolean(nonIntelAutoDetected)}
                };
                return emitOpError(out, kD08Command, vendorRc, refusalMsg, data);
            }
            busPtr = bundle.lowLevel.get();
        }

        const S04bLaunchDecision dec = evaluateS04bMainWindowLaunch(
            ctx, actionName, busPtr, mode, static_cast<unsigned>(maxPolls));
        const Fields data = {
            {"subcommand", quote("hedt-tools")},
            {"op", quote("launch-audit")},
            {"offline", boolean(!needsLiveProbe)},
            {"hardware_accessed", boolean(needsLiveProbe)},
            {"action", quote(actionName)},
            {"allowed", boolean(dec.allowed)},
            {"hidden_tier2", boolean(dec.hiddenTier2)},
            {"target_panel", quote(dec.targetPanel)},
            {"warning_title", quote(dec.warningTitle)},
            {"warning_body", quote(dec.warningBody)}
        };
        if (dec.error == -EINVAL) {
            return emitUsageError(out, kD08Command, "Unknown launch-audit --action: " + actionName);
        }
        return r9EmitEnvelope(out, kD08Command, dec.error == 0 ? 0 : 3, dec.error,
                              dec.error == 0 ? std::string() : dec.warningBody, data);
    }

    // Hardware-writing HEDT tools: voltage-skew, ratio-skew, freq-valid
    R9CliLazyHardware lazyHw(factory);
    R9LiveTransportBundle bundle;
    const int acqRc = lazyHw.acquire(bundle, &err);
    if (acqRc != 0) return emitOpError(out, kD08Command, acqRc, err);
    if (const int guardRc = requireIntelLiveHostOrEmit(bundle, "hedt-tools", out)) return guardRc;

    if (op == "voltage-skew") {
        const HedtVoltageSkewMode sm = (skewModeStr == "conservative")
            ? HedtVoltageSkewMode::ConservativeMidSkew
            : HedtVoltageSkewMode::NormalLinearSkew;
        const HedtVoltageSkewResult res = IntelHedtWindowTool::applyVoltageSkew(
            *bundle.lowLevel, cores, targetMv, sm, mode);
        Fields data = {
            {"subcommand", quote("hedt-tools")},
            {"op", quote("voltage-skew")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(res.status.error == 0)},
            {"mode", quote(executionModeName(mode))},
            {"skew_mode", quote(skewModeStr)},
            {"target_mv", number(targetMv)},
            {"computed_voltages_mv", jsonDoubleArray(res.computedVoltagesMv)}
        };
        appendStatusFields(data, res.status);
        if (res.status.error != 0) {
            return emitOpError(out, kD08Command, res.status.error, "HEDT voltage-skew failed", data);
        }
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    if (op == "ratio-skew") {
        const HedtRatioSkewResult res = IntelHedtWindowTool::applyRatioSkew(
            *bundle.lowLevel, cores, static_cast<std::uint8_t>(baseRatio),
            static_cast<int>(pctWorst), mode);
        Fields data = {
            {"subcommand", quote("hedt-tools")},
            {"op", quote("ratio-skew")},
            {"offline", boolean(false)},
            {"hardware_accessed", boolean(true)},
            {"applied", boolean(res.status.error == 0)},
            {"mode", quote(executionModeName(mode))},
            {"base_ratio", number(static_cast<double>(baseRatio))},
            {"pct_worst", number(static_cast<double>(pctWorst))},
            {"best_core_count", number(static_cast<double>(res.bestCoreCount))},
            {"per_core_ratios", jsonUintArray(res.perCoreRatios)},
            {"max_ratio_pc_writes", jsonUintArray(res.maxRatioPcWrites)}
        };
        appendStatusFields(data, res.status);
        if (res.status.error != 0) {
            return emitOpError(out, kD08Command, res.status.error, "HEDT ratio-skew failed", data);
        }
        return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
    }

    // op == "freq-valid"
    FreqValidTool fv;
    const ActionStatus initSt = fv.init(*bundle.lowLevel, cpus, mode);
    if (initSt.error != 0) {
        return emitOpError(out, kD08Command, initSt.error, "FreqValid init failed");
    }

    CliPlatformEnv env(opts.getString("--motherboard"), opts.getString("--cpu-brand"));
    FreqValidRequest req;
    req.targetCpuIndex = static_cast<unsigned>(targetCpu);
    req.baseRatio = static_cast<std::uint8_t>(baseRatio);
    req.validationRatio = static_cast<std::uint8_t>(validationRatio);
    req.isHybrid = opts.hasFlag("--hybrid");
    req.targetWindowName = opts.getString("--target-window", "cpuz_x64.exe");

    const ActionStatus applySt = fv.applyValidation(*bundle.lowLevel, env, req, mode);
    bool restored = false;
    ActionStatus restoreSt;
    if (applySt.error == 0 && !opts.hasFlag("--no-restore")) {
        restoreSt = fv.closeRestore(*bundle.lowLevel, cpus,
                                    opts.hasFlag("--restore-ring-downbin"), mode);
        restored = (restoreSt.error == 0);
    }

    ActionStatus merged = applySt;
    if (merged.error == 0 && restoreSt.error != 0) merged.error = restoreSt.error;
    for (std::size_t q = 0; q < restoreSt.quirksTriggered.size(); ++q) {
        merged.addQuirk(restoreSt.quirksTriggered[q].c_str());
    }

    Fields data = {
        {"subcommand", quote("hedt-tools")},
        {"op", quote("freq-valid")},
        {"offline", boolean(false)},
        {"hardware_accessed", boolean(true)},
        {"applied", boolean(merged.error == 0)},
        {"mode", quote(executionModeName(mode))},
        {"saved_1ad", quote(r9HexString(fv.saved1ad(), 8u))},
        {"saved_1ae", quote(r9HexString(fv.saved1ae(), 8u))},
        {"saved_650", quote(r9HexString(fv.saved650(), 8u))},
        {"window_found", boolean(fv.lastWindowFound())},
        {"restored", boolean(restored)}
    };
    appendStatusFields(data, merged);
    if (merged.error != 0) {
        return emitOpError(out, kD08Command, merged.error, "FreqValid execution failed", data);
    }
    return r9EmitEnvelope(out, kD08Command, 0, 0, "", data);
}

} // namespace

bool isR9D08Command(const std::string &name) {
    return name == kD08Command;
}

int runR9D08Command(const std::vector<std::string> &args,
                    std::ostream &out,
                    const BackendFactory &factory) {
    if (args.empty() || !isR9D08Command(args[0])) {
        return emitUsageError(out, args.empty() ? std::string() : args[0], "Unknown D08 command");
    }
    if (args.size() < 2u || args[1].empty() || args[1][0] == '-') {
        return emitUsageError(
            out, kD08Command,
            "Missing subcommand for r9-intel-xoc-pm (expected: adl-xoc, arl-xoc, gnr-xoc, nvl-xoc, "
            "pm0, pm2, pm3, perfbias, arc-oc, hgs, perf-metrics, hedt-tools)");
    }

    const std::string &sub = args[1];
    if (sub == "adl-xoc")      return runAdlXoc(args, out, factory);
    if (sub == "arl-xoc")      return runArlXoc(args, out, factory);
    if (sub == "gnr-xoc")      return runGnrXoc(args, out, factory);
    if (sub == "nvl-xoc")      return runNvlXoc(args, out, factory);
    if (sub == "pm0")          return runPm0(args, out, factory);
    if (sub == "pm2")          return runPm2(args, out, factory);
    if (sub == "pm3")          return runPm3(args, out, factory);
    if (sub == "perfbias")     return runPerfBias(args, out, factory);
    if (sub == "arc-oc")       return runArcOc(args, out, factory);
    if (sub == "hgs")          return runHgs(args, out, factory);
    if (sub == "perf-metrics") return runPerfMetrics(args, out, factory);
    if (sub == "hedt-tools")   return runHedtTools(args, out, factory);

    return emitUsageError(out, kD08Command, "Unknown subcommand for r9-intel-xoc-pm: " + sub);
}

const char *r9D08HelpAppendix() {
    return "\nR9 Domain D08 (Intel XOC, PM0/2/3, PerfBias, Arc OC, HGS, PerfMetrics & HEDT Tools):\n"
           "  r9-intel-xoc-pm <subcommand> [options] [--capture FILE] [--mode safe|replay] [--apply] [--json]\n"
           "    Subcommands:\n"
           "      adl-xoc       --op read|step-p|step-e|step-ring|apply-voltages|save-profile|load-profile\n"
           "      arl-xoc       --op read|init|step-p|step-e|step-ring|apply-voltages|save-profile|load-profile\n"
           "      gnr-xoc       --op read|predict-r23|init|step-core|step-ring|apply-voltages|apply-r23\n"
           "      nvl-xoc       --op read|init|step-p|step-e|step-ring|apply-voltages|save-profile|load-profile\n"
           "      pm0           Read-only PM0 monitor (--cpus LIST --bclk-mhz M --tcc C --arl --ticks N --interval-ms MS)\n"
           "      pm2           Read-only GNR-SP PM2 monitor (--cpus LIST --bclk-mhz M --max-ocmb-polls N)\n"
           "      pm3           Read-only NVL PM3 monitor (--cpus LIST --use-adc --motherboard NAME --ticks N)\n"
           "      perfbias      --family intel|arl|gnr-sp --op read|apply [--preset NAME] [--enable BOOL]\n"
           "      arc-oc        --op status|refresh|apply [--freq-offset M --volt-offset V --power-limit W]\n"
           "      hgs           --op probe|read|write [--row N --class C --perf V --ee V]\n"
           "      perf-metrics  --op sample|status|enable|disable [--cpus LIST --samples N --clear-after]\n"
           "      hedt-tools    --op report|launch-audit|hotkey-loop|voltage-skew|ratio-skew|freq-valid\n"
           "    Safety: Read-only telemetry runs without --apply; all hardware writes require explicit --apply.\n";
}

} } // namespace octool::cli
