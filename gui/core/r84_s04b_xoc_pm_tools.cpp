// SPDX-License-Identifier: GPL-2.0-only
#include "r84_s04b_xoc_pm_tools.h"
#include "bounded_json.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>

namespace octool { namespace core { namespace r84_s04b {

// Out-of-line C++11 definitions for static constexpr class constants that may
// be ODR-used (e.g. via std::min/std::max or const reference) at -O0.
constexpr int AdlXocController::kPatchMinExclusiveMv;
constexpr int AdlXocController::kPatchMaxInclusiveMv;
constexpr int AdlXocController::kPatchVoltageMv;
constexpr std::uint32_t AdlXocController::kPatchDelayUs;
constexpr std::uint16_t ArlXocController::kArlVrmId;
constexpr int ArlXocController::kMaxVoltageLimitMv;
constexpr std::uint32_t ArlXocController::kRingFallbackTemplate;
constexpr std::uint16_t GnrXocController::kGnrVrmId;
constexpr int GnrXocController::kMaxVcoreMv;
constexpr int NvlXocController::kCheckVrmAltCode;
constexpr std::uint16_t NvlXocController::kVrmIdAlt;
constexpr std::uint16_t NvlXocController::kVrmIdDefault;
constexpr int NvlXocController::kMaxVcoreMv;
constexpr int NvlXocController::kMaxVoltageLimitMv;
constexpr std::uint8_t NvlXocController::kOcmbStepdownStatus;
constexpr int NvlXocController::kOcmbStepdownDeltaMv;
constexpr std::uint32_t NvlXocController::kOverrideModeBit;
constexpr std::uint32_t NvlXocController::kCoreFallbackTemplate;
constexpr std::uint32_t NvlXocController::kRingFallbackTemplate;

namespace {

std::string trimWhitespace(const std::string &s) {
    std::size_t first = 0;
    while (first < s.size() &&
           (s[first] == ' ' || s[first] == '\t' || s[first] == '\r' || s[first] == '\n')) {
        ++first;
    }
    std::size_t last = s.size();
    while (last > first &&
           (s[last - 1] == ' ' || s[last - 1] == '\t' || s[last - 1] == '\r' || s[last - 1] == '\n')) {
        --last;
    }
    return s.substr(first, last - first);
}

bool parseStrictInt(const std::string &text, int &out) {
    const std::string t = trimWhitespace(text);
    if (t.empty()) return false;
    char *endPtr = nullptr;
    errno = 0;
    const long v = std::strtol(t.c_str(), &endPtr, 10);
    if (errno != 0 || endPtr != t.c_str() + t.size()) return false;
    if (v < static_cast<long>(std::numeric_limits<int>::min()) ||
        v > static_cast<long>(std::numeric_limits<int>::max())) {
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

bool parseStrictDouble(const std::string &text, double &out) {
    const std::string t = trimWhitespace(text);
    if (t.empty()) return false;
    char *endPtr = nullptr;
    errno = 0;
    const double v = std::strtod(t.c_str(), &endPtr);
    if (errno != 0 || endPtr != t.c_str() + t.size() || !std::isfinite(v)) return false;
    out = v;
    return true;
}

bool parseStrictDoubleAsInt(const std::string &text, int &out) {
    double v = 0.0;
    if (!parseStrictDouble(text, v)) return false;
    if (v < static_cast<double>(std::numeric_limits<int>::min()) ||
        v > static_cast<double>(std::numeric_limits<int>::max())) {
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

int parseReplayInt(const std::string &text) {
    const std::string t = trimWhitespace(text);
    if (t.empty()) return 0;
    char *endPtr = nullptr;
    errno = 0;
    const long long v = std::strtoll(t.c_str(), &endPtr, 10);
    if (endPtr == t.c_str()) return 0;
    const long long kIntMin = static_cast<long long>(std::numeric_limits<int>::min());
    const long long kIntMax = static_cast<long long>(std::numeric_limits<int>::max());
    if (errno == ERANGE) {
        return (v < 0) ? std::numeric_limits<int>::min() : std::numeric_limits<int>::max();
    }
    if (v < kIntMin) return std::numeric_limits<int>::min();
    if (v > kIntMax) return std::numeric_limits<int>::max();
    return static_cast<int>(v);
}

std::vector<std::string> splitLines(const std::string &text) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t nl = text.find('\n', start);
        std::string line = (nl == std::string::npos) ? text.substr(start)
                                                     : text.substr(start, nl - start);
        if (!line.empty() && line[line.size() - 1u] == '\r') {
            line.erase(line.size() - 1u);
        }
        if (nl == std::string::npos) {
            if (!line.empty()) lines.push_back(line);
            break;
        }
        lines.push_back(line);
        start = nl + 1u;
    }
    return lines;
}

std::string formatFixed(double v, int precision) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", precision, v);
    return std::string(buf);
}

std::string formatHex32(std::uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08x", static_cast<unsigned>(v));
    return std::string(buf);
}

int rmwMsrMask(R8LowLevelBus &bus, unsigned cpu, std::uint32_t reg,
               std::uint64_t setMask, std::uint64_t clearMask) {
    std::uint64_t cur = 0;
    int rc = bus.msrRead(cpu, reg, cur);
    if (rc != 0) return rc;
    cur = (cur & ~clearMask) | setMask;
    return bus.msrWrite(cpu, reg, cur);
}

int writeRingDownbinDisable(OcmbMailbox &mb, bool disable, ExecutionMode mode, ActionStatus &st) {
    const OcmbResult getRes = mb.transact(0u, 0x80000018u, 0u, true, false, mode, true);
    if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (getRes.error != 0) return getRes.error;
    std::uint32_t eax = getRes.data;
    if (disable) eax |= 0x00000002u;
    else eax &= ~0x00000002u;
    const OcmbResult setRes = mb.transact(0u, 0x80000019u, eax, true, false, mode, true);
    if (setRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (setRes.error != 0) return setRes.error;
    if (mode == ExecutionMode::SafeHardwareWrite && setRes.statusByte != 0u) return -EIO;
    return 0;
}

int writeLegacyMiscFlagsDisable(OcmbMailbox &mb, ExecutionMode mode, ActionStatus &st) {
    // Models disable_ringdownbin + set_tvb_clip(false) + disable_volt_opt + disable_vmax
    // via OCMB 0x80000018/0x80000019 misc turbo/TVB control bits (0x1e; bit 2 = disable TVB clip).
    const OcmbResult getRes = mb.transact(0u, 0x80000018u, 0u, true, false, mode, true);
    if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (getRes.error != 0) return getRes.error;
    const std::uint32_t eax = getRes.data | 0x0000001eu; // ringdownbin + tvb_clip(false) + volt_opt + vmax
    const OcmbResult setRes = mb.transact(0u, 0x80000019u, eax, true, false, mode, true);
    if (setRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (setRes.error != 0) return setRes.error;
    if (mode == ExecutionMode::SafeHardwareWrite && setRes.statusByte != 0u) return -EIO;
    return 0;
}

int writePerCoreOverrideEnable(OcmbMailbox &mb, ExecutionMode mode, ActionStatus &st) {
    // Exact ELF percoreoverride_en (0x37eff0): OCMB 0x80000014 (GET) -> bit 3 (| 8u) -> 0x80000015 (SET).
    const OcmbResult getRes = mb.transact(0u, 0x80000014u, 0u, true, true, mode, true);
    if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (getRes.error != 0) return getRes.error;
    const OcmbResult setRes = mb.transact(0u, 0x80000015u, getRes.data | 8u, true, false, mode, true);
    if (setRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (setRes.error != 0) return setRes.error;
    if (mode == ExecutionMode::SafeHardwareWrite && setRes.statusByte != 0u) return -EIO;
    return 0;
}

int writeMaxVoltageLimitDomain(OcmbMailbox &mb, unsigned domain, int mv,
                               ExecutionMode mode, ActionStatus &st) {
    // Exact ELF set_max_voltage_limit (0x38db20): OCMB 0x80000028 (GET) / 0x80000029 (SET),
    // domain in bits [15:8], preserving upper byte [31:24] (old & 0xff000000u).
    const std::uint32_t cmdGet = 0x80000028u | ((domain & 0xffu) << 8);
    const std::uint32_t cmdSet = 0x80000029u | ((domain & 0xffu) << 8);
    const OcmbResult getRes = mb.transact(0u, cmdGet, 0u, true, false, mode, true);
    if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (getRes.error != 0) return getRes.error;
    const std::uint32_t vid = encodeOcmbVid(mv) & 0x00ffffffu;
    const std::uint32_t eax = (getRes.data & 0xff000000u) | vid;
    const OcmbResult setRes = mb.transact(0u, cmdSet, eax, true, false, mode, true);
    if (setRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (setRes.error != 0) return setRes.error;
    if (mode == ExecutionMode::SafeHardwareWrite && setRes.statusByte != 0u) return -EIO;
    return 0;
}

int writePerCoreOcmbVoltage(OcmbMailbox &mb, unsigned cpu, int mv, bool overrideMode,
                            ExecutionMode mode, ActionStatus &st) {
    const OcmbResult getRes = mb.transact(cpu, 0x80000010u, 0u, true, false, mode, true);
    if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (getRes.error != 0) return getRes.error;
    std::uint32_t eax = (getRes.data & 0xffe000ffu) | ((encodeOcmbVid(mv) & 0xfffu) << 8);
    if (overrideMode) eax |= NvlXocController::kOverrideModeBit;
    const OcmbResult setRes = mb.transact(cpu, 0x80000011u, eax, true, false, mode, true);
    if (setRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (setRes.error != 0) return setRes.error;
    if (mode == ExecutionMode::SafeHardwareWrite && setRes.statusByte != 0u) return -EIO;
    return 0;
}

int writeRingOcmbVoltage(OcmbMailbox &mb, int mv, bool overrideMode,
                         ExecutionMode mode, ActionStatus &st) {
    const OcmbResult getRes = mb.transact(0u, 0x80000210u, 0u, true, false, mode, true);
    if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (getRes.error != 0) return getRes.error;
    std::uint32_t base = (getRes.data == 0u) ? ArlXocController::kRingFallbackTemplate : getRes.data;
    std::uint32_t eax = (base & 0xffe000ffu) | ((encodeOcmbVid(mv) & 0xfffu) << 8);
    if (overrideMode) eax |= NvlXocController::kOverrideModeBit;
    const OcmbResult setRes = mb.transact(0u, 0x80000211u, eax, true, false, mode, true);
    if (setRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (setRes.error != 0) return setRes.error;
    if (mode == ExecutionMode::SafeHardwareWrite && setRes.statusByte != 0u) return -EIO;
    return 0;
}

int readMsr198RatioAndVid(R8LowLevelBus &bus, unsigned cpu, double &ratioOut, int &vidMvOut) {
    std::uint64_t val = 0;
    const int rc = bus.msrRead(cpu, kMsrPerfStatus, val);
    if (rc != 0) return rc;
    const std::uint32_t eax = static_cast<std::uint32_t>(val & 0xffffffffu);
    const std::uint32_t edx = static_cast<std::uint32_t>(val >> 32);
    ratioOut = static_cast<double>((eax >> 8) & 0xffu);
    vidMvOut = static_cast<int>((static_cast<std::uint32_t>(edx & 0xffffu) * 1000u) >> 13);
    return 0;
}

int readMsr19cDtsTemp(R8LowLevelBus &bus, unsigned cpu, int tccTempC, int &tempOut,
                      std::uint32_t &thermLogOut) {
    std::uint64_t val = 0;
    const int rc = bus.msrRead(cpu, kMsrThermStatus, val);
    if (rc != 0) return rc;
    const std::uint32_t eax = static_cast<std::uint32_t>(val & 0xffffffffu);
    const int digitalReadout = static_cast<int>((eax >> 16) & 0x7fu);
    tempOut = tccTempC - digitalReadout;
    thermLogOut = eax & 0xffffu;
    return 0;
}

void readClippingLogs(R8LowLevelBus &bus, unsigned cpu, ClippingSummary &out) {
    std::uint64_t v = 0;
    if (bus.msrRead(cpu, kMsrCorePerfLimit, v) == 0) {
        out.corePerfLimitReasons = static_cast<std::uint32_t>(v & 0xffffffffu);
    }
    if (bus.msrRead(cpu, kMsrRingPerfLimit, v) == 0) {
        out.ringPerfLimitReasons = static_cast<std::uint32_t>(v & 0xffffffffu);
    }
}

} // namespace

// ============================================================================
// 0. Shared Catalog, OcmbMailbox, Codecs & Launch Evaluator
// ============================================================================

const std::vector<S04bClassMeta> &s04bClassCatalog() {
    static const std::vector<S04bClassMeta> catalog = {
        {"adl_xoc",            "D", true,  false, "ADL XOC dialog (patchit_in/out 2050mV, 7-line .sav)"},
        {"arl_xoc",            "D", true,  false, "ARL XOC dialog (EC-SMBus 0x22:1, fixes Q04 ECoreV target)"},
        {"gnr_xoc",            "D", true,  false, "GNR-SP XOC dialog (-110C R23 curve, xoc_set(), fixes Q08)"},
        {"nvl_xoc",            "D", true,  true,  "NVL XOC dialog (7 R8 diffs: VRM_PARENT<=2400mV, PB5/6 labels, PB9/7 +1/bit20/0x12)"},
        {"intel_pm0",          "E", false, false, "Intel Monitor PM0 (1000 ms timer, tabular per-core telemetry)"},
        {"intel_pm2",          "E", false, false, "GNR-SP Intel Monitor PM2 (bounded OCMB 0x1c fixing Q11)"},
        {"intel_pm2_worker",   "E", false, false, "GNR-SP PM2 worker1 (get_pm1 telemetry)"},
        {"intel_pm2_worker2",  "E", false, false, "GNR-SP PM2 worker2 (MSR 0x198/0x19c per-core)"},
        {"intel_pm3",          "E", false, true,  "NVL Intel Monitor PM3 (R8: MSR 0x196 probe, VZEDC ADC, tick%15 bounded 200-iter 0x1c)"},
        {"intel_pm3_worker",   "E", false, false, "NVL PM3 worker1 (NVL get_pm1 telemetry)"},
        {"intel_pm3_worker2",  "E", false, true,  "NVL PM3 worker2 (R8: MSR 0x196 fast path + MSR 0x198 fallback + ADC VFT)"},
        {"intel_perfbias",     "F", true,  false, "Intel GB Bias (MSR 0x48 bit 1 across all logical CPUs)"},
        {"arl_perf_bias",      "F", true,  false, "ARL Perf Bias (8 presets, MSR 0x48/0x1a4/0x1320..0x1327)"},
        {"gnr_sp_perf_bias",   "F", true,  false, "GNR-SP Perf Bias (8 presets, MSR 0x6d/0xcd/0x1a9 + L1/LLC invalidation)"},
        {"intel_hgs",          "F", true,  false, "Intel HGS / CCP0..11 (OCMB 0x80000026/0x80000027, bounded Q11/Q12)"},
        {"intel_perf_metric",  "F", false, false, "Intel Perf Metrics (MSR 0x345/38f/38d/3f1/3f2/329, fixes Q09)"},
        {"intel_hedt_window",  "F", true,  false, "Intel HEDT Skewed Voltage/Ratio + Hotkeys (fixes Q14/Q15/Q16)"},
        {"freq_valid",         "F", true,  false, "Freq Validation Tier-2 (fixes Q02 4B endbr64 no-ret SIGSEGV)"},
        {"intel_report_ui",    "F", false, false, "Intel Report Tier-2 (15+ OC concerns, 15 GNR-SP sections, Q20)"},
        {"arc_oc",             "F", true,  false, "Intel Arc IGCL OC Tier-2 (fixes Q01 exit(0) -> -ENODEV)"}
    };
    return catalog;
}

OcmbMailbox::OcmbMailbox(R8LowLevelBus &bus, unsigned maxPolls, std::uint32_t pollDelayUs)
    : bus_(bus), maxPolls_(maxPolls == 0u ? 1u : maxPolls), pollDelayUs_(pollDelayUs) {}

OcmbResult OcmbMailbox::transact(unsigned cpu, std::uint32_t cmdEdx, std::uint32_t dataEax,
                                 bool waitCompletion, bool trailingRead,
                                 ExecutionMode mode, bool legacyWasUnbounded) {
    OcmbResult res;
    const int vendorRc = r8RequireIntelCpu(bus_);
    if (vendorRc != 0) {
        res.error = vendorRc;
        return res;
    }
    const std::uint64_t wrVal =
        (static_cast<std::uint64_t>(cmdEdx) << 32) | static_cast<std::uint64_t>(dataEax);
    int rc = bus_.msrWrite(cpu, kMsrOcMailbox, wrVal);
    if (rc != 0) {
        res.error = rc;
        return res;
    }
    if (!waitCompletion) return res;

    const unsigned effectiveLimit =
        (mode == ExecutionMode::FaithfulElfReplay && legacyWasUnbounded)
            ? std::max(maxPolls_, 1000u)
            : maxPolls_;

    for (unsigned p = 0; p < effectiveLimit; ++p) {
        std::uint64_t rdVal = 0;
        rc = bus_.msrRead(cpu, kMsrOcMailbox, rdVal);
        if (rc != 0) {
            res.error = rc;
            return res;
        }
        res.polls = p + 1u;
        const std::uint32_t hi = static_cast<std::uint32_t>(rdVal >> 32);
        const std::uint32_t lo = static_cast<std::uint32_t>(rdVal & 0xffffffffu);
        if ((hi & 0x80000000u) == 0u) {
            res.statusByte = static_cast<std::uint8_t>(hi & 0xffu);
            res.data = lo;
            if (mode == ExecutionMode::FaithfulElfReplay && legacyWasUnbounded &&
                res.polls > maxPolls_) {
                res.unboundedSpinWitnessed = true;
            }
            if (trailingRead) {
                std::uint64_t trailVal = 0;
                rc = bus_.msrRead(cpu, kMsrOcMailbox, trailVal);
                if (rc != 0) res.error = rc;
            }
            return res;
        }
        if (pollDelayUs_ > 0u) {
            rc = bus_.clock().delayUs(pollDelayUs_);
            if (rc != 0) {
                res.error = rc;
                return res;
            }
        }
    }

    if (mode == ExecutionMode::FaithfulElfReplay && legacyWasUnbounded) {
        res.unboundedSpinWitnessed = true;
    }
    res.error = -ETIMEDOUT;
    return res;
}

OcmbResult OcmbMailbox::transactNvlCore(unsigned cpu, std::uint32_t physId,
                                        std::uint32_t baseCmdEdx, std::uint32_t dataEax,
                                        bool waitCompletion, ExecutionMode mode,
                                        bool legacyWasUnbounded) {
    const std::uint32_t routedCmd = baseCmdEdx | ((physId & 0x1fffu) << 13);
    return transact(cpu, routedCmd, dataEax, waitCompletion, false, mode, legacyWasUnbounded);
}

std::uint32_t encodeOcmbVid(int mv) {
    if (mv <= 0) return 0u;
    const double scaled = static_cast<double>(mv) / kOcmbVidScale;
    if (!std::isfinite(scaled) || scaled <= 0.0) return 0u;
    if (scaled >= static_cast<double>(0xfffu)) return 0xfffu;
    // Match ELF cvttsd2si truncation (Wr_IVR_L2, Wr_IVR_SA, set_max_voltage_limit).
    return static_cast<std::uint32_t>(static_cast<int>(scaled));
}

int decodeOcmbVid(std::uint32_t rawVid) {
    // Match ELF cvttsd2si truncation (rawVid_12bit * 1000.0 / 1024.0).
    return static_cast<int>(static_cast<double>(rawVid & 0xfffu) * kOcmbVidScale);
}

int encodeEcSmbus1p8V(int mv, std::uint8_t &encodedOut, ExecutionMode mode) {
    encodedOut = 0u;
    const int diff = (mv - kEcSmbus1p8BaseMv) / kEcSmbus1p8StepMv;
    if (mode == ExecutionMode::SafeHardwareWrite) {
        if (diff < -127 || diff > 127) return -ERANGE;
    }
    if (diff < 0) {
        const unsigned mag = static_cast<unsigned>(-diff) & 0x7fu;
        encodedOut = static_cast<std::uint8_t>(0x80u | mag);
    } else {
        encodedOut = static_cast<std::uint8_t>(static_cast<unsigned>(diff) & 0x7fu);
    }
    return 0;
}

int decodeEcSmbus1p8V(std::uint8_t raw) {
    const int mag = static_cast<int>(raw & 0x7fu);
    if ((raw & 0x80u) != 0u) return kEcSmbus1p8BaseMv - mag * kEcSmbus1p8StepMv;
    return kEcSmbus1p8BaseMv + mag * kEcSmbus1p8StepMv;
}

double granularStepSizeFromCode(std::uint32_t code) {
    switch (code & 7u) {
    case 2u: return 50.0;
    case 3u: return 33.33;
    case 4u: return 25.0;
    case 5u: return 100.0;
    case 6u: return 16.67;
    default: return 100.0;
    }
}

std::uint64_t fillEightBytes(std::uint8_t value) {
    std::uint64_t out = 0;
    for (unsigned i = 0; i < 8u; ++i) {
        out |= (static_cast<std::uint64_t>(value) << (i * 8u));
    }
    return out;
}

unsigned representativeCpuForCcd(const std::vector<CoreDescriptor> &cores, unsigned ccd) {
    for (std::size_t i = 0; i < cores.size(); ++i) {
        if (cores[i].ccd == ccd) return cores[i].cpuIndex;
    }
    if (ccd < cores.size()) return cores[ccd].cpuIndex;
    if (!cores.empty()) return cores[0].cpuIndex;
    return 0u;
}

std::uint32_t representativePhysIdForCcd(const std::vector<CoreDescriptor> &cores, unsigned ccd) {
    for (std::size_t i = 0; i < cores.size(); ++i) {
        if (cores[i].ccd == ccd) return cores[i].physId;
    }
    if (ccd < cores.size()) return cores[ccd].physId;
    if (!cores.empty()) return cores[0].physId;
    return ccd;
}

int writeUfsMinMaxRatioMsr(R8LowLevelBus &bus, unsigned cpu,
                           std::uint8_t minRatio, std::uint8_t maxRatio) {
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) return vendorRc;
    std::uint64_t cur = 0ULL;
    const int rc = bus.msrRead(cpu, kMsrUncoreRatioLimit, cur);
    if (rc != 0) return rc;
    const std::uint64_t next =
        (cur & ~0xffffULL) |
        (static_cast<std::uint64_t>(minRatio & 0x7fu) << 8) |
        static_cast<std::uint64_t>(maxRatio & 0x7fu);
    return bus.msrWrite(cpu, kMsrUncoreRatioLimit, next);
}

int writeNvlOcTurboRatioLimitsOcmb(R8LowLevelBus &bus, bool isECore, unsigned ccd,
                                   const std::vector<std::uint8_t> &ratios,
                                   ExecutionMode mode, unsigned maxPolls) {
    if (ratios.empty()) return -EINVAL;
    const int genRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (genRc != 0) return genRc;
    OcmbMailbox mb(bus, maxPolls);
    const std::uint32_t ecoreBit = isECore ? (1u << 26) : 0u;
    const std::uint32_t cuField = (ccd & 1u) << 21;
    for (unsigned i = 0u; i < 8u; ++i) {
        const std::uint8_t r = (i < ratios.size()) ? ratios[i] : ratios.front();
        const std::uint32_t commitBit = (i == 7u) ? (1u << 28) : 0u;
        const std::uint32_t cmdHi =
            0x8000002bu | commitBit | ecoreBit | cuField | (i << 8);
        const std::uint32_t dataLo =
            static_cast<std::uint32_t>(r) | ((i + 1u) << 8);
        const OcmbResult res = mb.transact(0u, cmdHi, dataLo, true, false, mode, true);
        if (res.error != 0) return res.error;
        if (mode == ExecutionMode::SafeHardwareWrite && res.statusByte != 0u) {
            return -EIO;
        }
    }
    return 0;
}

int rdCorePllRatioVoltageNew(R8LowLevelBus &bus, unsigned cpu,
                             double &freqMhzOut, int &vidMvOut) {
    freqMhzOut = 0.0;
    vidMvOut = 0;
    const int genRc = r8RequireIntelGen(bus, kIntelGenGnr | kIntelGenNvl);
    if (genRc != 0) return genRc;
    std::uint64_t msr = 0;
    const int rc = bus.msrRead(cpu, kMsrCorePllRatioVolt, msr);
    if (rc != 0) return rc;
    const std::uint32_t eax = static_cast<std::uint32_t>(msr & 0xffffffffu);
    freqMhzOut = static_cast<double>(eax & 0xffffu) * kNvlPllFreqStepMhz;
    vidMvOut = static_cast<int>(static_cast<double>(eax >> 16) * kNvlPllVidStepMv);
    return 0;
}

ActionStatus setGranularFrequencyMinus(R8LowLevelBus &bus, unsigned cpu,
                                       bool isNvl, std::uint32_t physId,
                                       double deltaMhz, ExecutionMode mode,
                                       unsigned maxPolls, std::uint8_t *writtenStepsOut) {
    ActionStatus st;
    if (writtenStepsOut) *writtenStepsOut = 0u;
    if (mode == ExecutionMode::SafeHardwareWrite) {
        if (!std::isfinite(deltaMhz) || deltaMhz < 0.0) {
            st.error = -EINVAL;
            return st;
        }
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        st.error = vendorRc;
        return st;
    }
    OcmbMailbox mb(bus, maxPolls);
    const OcmbResult getRes = isNvl
        ? mb.transactNvlCore(cpu, physId, 0x80000026u, 0u, true, mode, true)
        : mb.transact(cpu, 0x80000026u, 0u, true, false, mode, true);
    if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (getRes.error != 0) {
        st.error = getRes.error;
        return st;
    }

    const double step = granularStepSizeFromCode(getRes.data & 7u);
    const double q = deltaMhz / step;
    int n = 0;
    if (!std::isfinite(q) || q <= 0.0) {
        n = 0;
    } else if (q >= 255.0) {
        n = 255;
    } else {
        n = static_cast<int>(q);
        if (100.0 * (q - static_cast<double>(n)) >= 50.0 && n < 255) ++n;
    }
    const std::uint8_t stepByte = static_cast<std::uint8_t>(n);
    if (writtenStepsOut) *writtenStepsOut = stepByte;

    const std::uint32_t payload =
        (getRes.data & 0xffff00ffu) | (static_cast<std::uint32_t>(stepByte) << 8);
    const bool waitSet = (mode == ExecutionMode::SafeHardwareWrite);
    if (!waitSet) st.addQuirk("Q12");

    const OcmbResult setRes = isNvl
        ? mb.transactNvlCore(cpu, physId, 0x80000027u, payload, waitSet, mode, false)
        : mb.transact(cpu, 0x80000027u, payload, waitSet, false, mode, false);
    if (setRes.error != 0) {
        st.error = setRes.error;
        return st;
    }
    if (waitSet && setRes.statusByte != 0u) {
        st.error = -EIO;
        return st;
    }
    st.opsLog.push_back("granular_minus_steps=" + std::to_string(static_cast<unsigned>(stepByte)));
    return st;
}

int readGranularFrequencyMinus(R8LowLevelBus &bus, unsigned cpu,
                               bool isNvl, std::uint32_t physId,
                               double &deltaMhzOut, ExecutionMode mode,
                               unsigned maxPolls) {
    deltaMhzOut = 0.0;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) return vendorRc;
    OcmbMailbox mb(bus, maxPolls);
    const OcmbResult getRes = isNvl
        ? mb.transactNvlCore(cpu, physId, 0x80000026u, 0u, true, mode, true)
        : mb.transact(cpu, 0x80000026u, 0u, true, false, mode, true);
    if (getRes.error != 0) return getRes.error;
    const double step = granularStepSizeFromCode(getRes.data & 7u);
    const unsigned steps = (getRes.data >> 8) & 0xffu;
    deltaMhzOut = static_cast<double>(steps) * step;
    return 0;
}

S04bLaunchDecision evaluateS04bMainWindowLaunch(const S04bLaunchContext &ctx,
                                                const std::string &actionName,
                                                R8LowLevelBus *bus,
                                                ExecutionMode mode,
                                                unsigned maxPolls) {
    S04bLaunchDecision d;
    const auto isNonIntelBus = [&]() -> bool {
        return bus != nullptr && r8RequireIntelCpu(*bus) != 0;
    };
    if (actionName == "Monitoring") {
        if (ctx.isAmd || isNonIntelBus()) {
            d.error = ctx.isAmd ? -ENOTSUP : -ENODEV;
            d.warningTitle = "Error";
            d.warningBody = "Not Supported!";
            return d;
        }
        d.allowed = true;
        if (ctx.isNvl) d.targetPanel = "intel_pm3";
        else if (ctx.isGnrSp) d.targetPanel = "intel_pm2";
        else d.targetPanel = "intel_pm0";
        return d;
    }
    if (actionName == "Intel_Perf_Bais" || actionName == "Intel_Perf_Bias") {
        if (ctx.isAmd || isNonIntelBus()) {
            d.error = ctx.isAmd ? -ENOTSUP : -ENODEV;
            d.warningTitle = "Error";
            d.warningBody = "Not Supported!";
            return d;
        }
        d.allowed = true;
        if (ctx.isGnrSp) d.targetPanel = "gnr_sp_perf_bias";
        else if (ctx.isArl) d.targetPanel = "arl_perf_bias";
        else d.targetPanel = "intel_perfbias";
        return d;
    }
    if (actionName == "HGS") {
        if (ctx.isAmd) {
            d.error = -ENOTSUP;
            d.warningTitle = "Error";
            d.warningBody = "Not Supported!";
            return d;
        }
        bool supported = false;
        if (!bus) {
            d.error = -ENODEV;
            d.warningTitle = "Error";
            d.warningBody = "Not Supported!";
            return d;
        }
        const ActionStatus probe = IntelHgsTool::probeSupport(*bus, -1, supported, mode, maxPolls);
        if (probe.error != 0 || !supported) {
            d.error = probe.error != 0 ? probe.error : -ENOTSUP;
            d.warningTitle = "Error";
            d.warningBody = "Not Supported!";
            return d;
        }
        d.allowed = true;
        d.targetPanel = "intel_hgs";
        return d;
    }
    if (actionName == "Perf_Metrics") {
        if (ctx.isAmd) {
            d.error = -ENOTSUP;
            d.warningTitle = "Error";
            d.warningBody = "Not Supported!";
            return d;
        }
        bool avail = false;
        if (!bus) {
            d.error = -ENODEV;
            d.warningTitle = "Error";
            d.warningBody = "Not Supported!";
            return d;
        }
        const int rc = IntelPerfMetricTool::isAvailable(*bus, avail);
        if (rc != 0 || !avail) {
            d.error = rc != 0 ? rc : -ENOTSUP;
            d.warningTitle = "Error";
            d.warningBody = "Not Supported!";
            return d;
        }
        d.allowed = true;
        d.targetPanel = "intel_perf_metric";
        return d;
    }
    if (actionName == "Intel_HEDT") {
        // Unconditional launch (no AMD / HEDT guard in MainWindow).
        d.allowed = true;
        d.targetPanel = "intel_hedt_window";
        return d;
    }
    if (actionName == "Freq_Validation") {
        d.hiddenTier2 = true;
        if (ctx.isAmd || isNonIntelBus()) {
            d.error = ctx.isAmd ? -ENOTSUP : -ENODEV;
            d.warningTitle = "Error";
            d.warningBody = "Not Supported!";
            return d;
        }
        d.allowed = true;
        d.targetPanel = "freq_valid";
        return d;
    }
    if (actionName == "CPU_Report") {
        d.hiddenTier2 = true;
        d.allowed = true;
        d.targetPanel = "intel_report_ui";
        return d;
    }
    if (actionName == "ARC_OC") {
        d.hiddenTier2 = true;
        d.allowed = true;
        d.targetPanel = "arc_oc";
        return d;
    }
    d.error = -EINVAL;
    return d;
}

// ============================================================================
// 1. Group D -- Extreme-OC (XOC) Dialogs
// ============================================================================

// --- 1.1 adl_xoc ---

ActionStatus AdlXocController::patchitIn(R8LowLevelBus &bus, R8VrmController &vrm6926,
                                         int core0TempC) {
    ActionStatus st;
    patchActive_ = false;
    savedPatchVcoreMv_ = 0;
    const int genRc = r8RequireIntelGen(bus, kIntelGenAdlRpl);
    if (genRc != 0) {
        st.error = genRc;
        return st;
    }
    if (!xocRiskyChecked_ || core0TempC != 0) return st;

    const R8VrmTransferResult rd = vrm6926.readWord(kVrmRegVcoreMv);
    if (rd.error != 0) {
        st.error = rd.error;
        return st;
    }
    const int curMv = static_cast<int>(rd.rawValue);
    if (curMv > kPatchMinExclusiveMv && curMv <= kPatchMaxInclusiveMv) {
        savedPatchVcoreMv_ = curMv;
        const R8VrmTransferResult wr =
            vrm6926.writeWord(kVrmRegVcoreMv, static_cast<std::uint16_t>(kPatchVoltageMv));
        if (wr.error != 0) {
            st.error = wr.error;
            return st;
        }
        const int drc = bus.clock().delayUs(kPatchDelayUs);
        if (drc != 0) {
            st.error = drc;
            return st;
        }
        patchActive_ = true;
        st.opsLog.push_back("adl_patchit_in=2050mV_saved=" + std::to_string(curMv));
    }
    return st;
}

ActionStatus AdlXocController::patchitOut(R8LowLevelBus &bus, R8VrmController &vrm6926) {
    ActionStatus st;
    const int genRc = r8RequireIntelGen(bus, kIntelGenAdlRpl);
    if (genRc != 0) {
        st.error = genRc;
        return st;
    }
    if (!patchActive_) return st;
    const int drc = bus.clock().delayUs(kPatchDelayUs);
    const R8VrmTransferResult wr =
        vrm6926.writeWord(kVrmRegVcoreMv, static_cast<std::uint16_t>(savedPatchVcoreMv_));
    patchActive_ = false;
    if (drc != 0) st.error = drc;
    else if (wr.error != 0) st.error = wr.error;
    st.opsLog.push_back("adl_patchit_out_restore=" + std::to_string(savedPatchVcoreMv_));
    return st;
}

ActionStatus AdlXocController::stepBigCoreRatio(R8LowLevelBus &bus, R8VrmController &vrm6926,
                                                int delta, int core0TempC, ExecutionMode mode) {
    ActionStatus st;
    const int nextRatio = state_.pRatio + delta;
    if (mode == ExecutionMode::SafeHardwareWrite && (nextRatio < 1 || nextRatio > 120)) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenAdlRpl);
    if (genRc != 0) {
        st.error = genRc;
        return st;
    }
    const ActionStatus pin = patchitIn(bus, vrm6926, core0TempC);
    st.opsLog.insert(st.opsLog.end(), pin.opsLog.begin(), pin.opsLog.end());
    if (pin.error != 0) {
        st.error = pin.error;
        return st;
    }

    int opErr = 0;
    const std::uint8_t rByte = static_cast<std::uint8_t>(nextRatio & 0xff);
    opErr = bus.msrWrite(0u, kMsrTurboRatioLimit, fillEightBytes(rByte));
    if (opErr == 0) {
        OcmbMailbox mb(bus);
        const OcmbResult getRes = mb.transact(0u, 0x80000010u, 0u, true, false, mode, true);
        if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
        opErr = getRes.error;
        if (opErr == 0) {
            const std::uint32_t nextEax = (getRes.data & 0xffffff00u) | rByte;
            const OcmbResult setRes = mb.transact(0u, 0x80000011u, nextEax, true, false, mode, true);
            opErr = setRes.error;
        }
        if (opErr == 0) {
            // patch_adl_avx(0): OCMB 0x8000001b with 0x400
            const OcmbResult avxRes =
                mb.transact(0u, 0x8000001bu, 0x00000400u, mode == ExecutionMode::SafeHardwareWrite,
                            false, mode, false);
            opErr = avxRes.error;
        }
    }

    const ActionStatus pout = patchitOut(bus, vrm6926);
    st.opsLog.insert(st.opsLog.end(), pout.opsLog.begin(), pout.opsLog.end());
    if (opErr != 0) {
        st.error = opErr;
        return st;
    }
    if (pout.error != 0) {
        st.error = pout.error;
        return st;
    }
    state_.pRatio = nextRatio;
    st.opsLog.push_back("adl_p_ratio=" + std::to_string(nextRatio));
    return st;
}

ActionStatus AdlXocController::stepSmallCoreRatio(R8LowLevelBus &bus, int delta) {
    ActionStatus st;
    const int nextRatio = state_.eRatio + delta;
    if (nextRatio < 1 || nextRatio > 120) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenAdlRpl);
    if (genRc != 0) {
        st.error = genRc;
        return st;
    }
    const int rc = bus.msrWrite(0u, kMsrAtomTurboLimit,
                                fillEightBytes(static_cast<std::uint8_t>(nextRatio)));
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    state_.eRatio = nextRatio;
    st.opsLog.push_back("adl_e_ratio=" + std::to_string(nextRatio));
    return st;
}

ActionStatus AdlXocController::stepRingRatio(R8LowLevelBus &bus, int delta, ExecutionMode mode) {
    ActionStatus st;
    const int nextRatio = state_.ringRatio + delta;
    if (mode == ExecutionMode::SafeHardwareWrite && (nextRatio < 1 || nextRatio > 120)) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenAdlRpl);
    if (genRc != 0) {
        st.error = genRc;
        return st;
    }
    OcmbMailbox mb(bus);
    int rc = writeRingDownbinDisable(mb, true, mode, st);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    const std::uint8_t rByte = static_cast<std::uint8_t>(nextRatio & 0x7f);
    rc = writeUfsMinMaxRatioMsr(bus, 0u, rByte, rByte);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    state_.ringRatio = nextRatio;
    st.opsLog.push_back("adl_ring_ratio=" + std::to_string(nextRatio));
    return st;
}

ActionStatus AdlXocController::applyVoltages(R8LowLevelBus &bus, R8VrmController &vrm6926,
                                             R8VrmController &vrm2940, const AdlXocVoltages &v,
                                             ExecutionMode mode) {
    ActionStatus st;
    if (mode == ExecutionMode::SafeHardwareWrite) {
        if (v.applyVcore && (v.vcoreMv < 0 || v.vcoreMv > 3000)) {
            st.error = -ERANGE;
            return st;
        }
        if (v.applyVrm2940 && (v.vrm2940Mv < 0 || v.vrm2940Mv > 3000)) {
            st.error = -ERANGE;
            return st;
        }
        if (v.applyIvrSa && (v.ivrSaMv < 0 || v.ivrSaMv > 3000)) {
            st.error = -ERANGE;
            return st;
        }
        if (v.applyIvrL2 && (v.ivrL2Mv < 0 || v.ivrL2Mv > 3000)) {
            st.error = -ERANGE;
            return st;
        }
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenAdlRpl);
    if (genRc != 0) {
        st.error = genRc;
        return st;
    }
    if (v.applyVcore) {
        const R8VrmTransferResult wr =
            vrm6926.writeWord(kVrmRegVcoreMv, static_cast<std::uint16_t>(v.vcoreMv));
        if (wr.error != 0) {
            st.error = wr.error;
            return st;
        }
        state_.vcoreMv = v.vcoreMv;
        st.opsLog.push_back("adl_vrm6926=" + std::to_string(v.vcoreMv));
    }
    if (v.applyVrm2940) {
        const R8VrmTransferResult wr =
            vrm2940.writeWord(kVrmRegAuxMv, static_cast<std::uint16_t>(v.vrm2940Mv));
        if (wr.error != 0) {
            st.error = wr.error;
            return st;
        }
        state_.vrm2940Mv = v.vrm2940Mv;
        st.opsLog.push_back("adl_vrm2940=" + std::to_string(v.vrm2940Mv));
    }
    OcmbMailbox mb(bus);
    if (v.applyIvrSa) {
        const OcmbResult getRes = mb.transact(0u, 0x80000410u, 0u, true, false, mode, true);
        if (getRes.error != 0) { st.error = getRes.error; return st; }
        // Raw ELF Wr_IVR_SA (0x38c640): and esi, 0xffe000ff; or esi, 0x100000 (Override bit 20).
        const std::uint32_t eax =
            (getRes.data & 0xffe000ffu) | ((encodeOcmbVid(v.ivrSaMv) & 0xfffu) << 8) |
            NvlXocController::kOverrideModeBit;
        const OcmbResult setRes = mb.transact(0u, 0x80000411u, eax, true, false, mode, true);
        if (setRes.error != 0) { st.error = setRes.error; return st; }
        state_.ivrSaMv = v.ivrSaMv;
        st.opsLog.push_back("adl_ivr_sa=" + std::to_string(v.ivrSaMv));
    }
    if (v.applyIvrL2) {
        const OcmbResult getRes = mb.transact(0u, 0x80000510u, 0u, true, false, mode, true);
        if (getRes.error != 0) { st.error = getRes.error; return st; }
        // Raw ELF Wr_IVR_L2 (0x38c560): and esi, 0xffe000ff; or esi, 0x100000 (Override bit 20).
        const std::uint32_t eax =
            (getRes.data & 0xffe000ffu) | ((encodeOcmbVid(v.ivrL2Mv) & 0xfffu) << 8) |
            NvlXocController::kOverrideModeBit;
        const OcmbResult setRes = mb.transact(0u, 0x80000511u, eax, true, false, mode, true);
        if (setRes.error != 0) { st.error = setRes.error; return st; }
        state_.ivrL2Mv = v.ivrL2Mv;
        st.opsLog.push_back("adl_ivr_l2=" + std::to_string(v.ivrL2Mv));
    }
    return st;
}

ActionStatus AdlXocController::saveProfile(ProfileStore &store, const std::string &path) const {
    ActionStatus st;
    std::ostringstream oss;
    oss << state_.vcoreMv << '\n'
        << state_.vrm2940Mv << '\n'
        << state_.ivrSaMv << '\n'
        << state_.ivrL2Mv << '\n'
        << state_.pRatio << '\n'
        << state_.eRatio << '\n'
        << state_.ringRatio << '\n';
    const std::string text = oss.str();
    const std::vector<std::uint8_t> bytes(text.begin(), text.end());
    st.error = store.writeBytes(path, bytes);
    return st;
}

ActionStatus AdlXocController::loadProfile(ProfileStore &store, const std::string &path,
                                           R8LowLevelBus *bus, R8VrmController *vrm6926,
                                           R8VrmController *vrm2940, ExecutionMode mode,
                                           const std::vector<CoreDescriptor> *cores,
                                           int core0TempC) {
    ActionStatus st;
    std::vector<std::uint8_t> bytes;
    const int rc = store.readBytes(path, bytes);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    const std::string text(bytes.begin(), bytes.end());
    const std::vector<std::string> lines = splitLines(text);
    if (lines.size() < 7u) {
        st.error = -EINVAL;
        return st;
    }
    int vals[7] = {0, 0, 0, 0, 0, 0, 0};
    for (std::size_t i = 0; i < 7u; ++i) {
        if (!parseStrictInt(lines[i], vals[i])) {
            st.error = -EINVAL;
            return st;
        }
    }
    if (mode == ExecutionMode::SafeHardwareWrite) {
        if (vals[4] < 0 || vals[4] > 120 ||
            vals[5] < 0 || vals[5] > 120 ||
            vals[6] < 0 || vals[6] > 120) {
            st.error = -ERANGE;
            return st;
        }
        if (bus && vrm6926 && vrm2940) {
            if (vals[0] < 0 || vals[0] > 3000 ||
                vals[1] < 0 || vals[1] > 3000 ||
                vals[2] < 0 || vals[2] > 3000 ||
                vals[3] < 0 || vals[3] > 3000) {
                st.error = -ERANGE;
                return st;
            }
        }
    }
    if (bus && vrm6926 && vrm2940) {
        const int genRc = r8RequireIntelGen(*bus, kIntelGenAdlRpl);
        if (genRc != 0) {
            st.error = genRc;
            return st;
        }
    }

    state_.vcoreMv = vals[0];
    state_.vrm2940Mv = vals[1];
    state_.ivrSaMv = vals[2];
    state_.ivrL2Mv = vals[3];
    state_.pRatio = vals[4];
    state_.eRatio = vals[5];
    state_.ringRatio = vals[6];

    if (bus && vrm6926 && vrm2940) {
        AdlXocVoltages v;
        v.vcoreMv = state_.vcoreMv;
        v.vrm2940Mv = state_.vrm2940Mv;
        v.ivrSaMv = state_.ivrSaMv;
        v.ivrL2Mv = state_.ivrL2Mv;
        v.applyVcore = true;
        v.applyVrm2940 = true;
        v.applyIvrSa = true;
        v.applyIvrL2 = true;
        st = applyVoltages(*bus, *vrm6926, *vrm2940, v, mode);
        if (st.error != 0) return st;

        OcmbMailbox mb(*bus);
        const auto writePerCoreRatio1c1d = [&](unsigned cpu, std::uint8_t ratioByte) -> int {
            const OcmbResult g1c = mb.transact(cpu, 0x8000001cu, 0u, true, false, mode, true);
            if (g1c.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (g1c.error != 0) return g1c.error;
            const std::uint32_t next1d = (g1c.data & 0xffffff00u) | static_cast<std::uint32_t>(ratioByte);
            const OcmbResult s1d = mb.transact(cpu, 0x8000001du, next1d, true, false, mode, true);
            if (s1d.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (s1d.error != 0) return s1d.error;
            if (mode == ExecutionMode::SafeHardwareWrite && s1d.statusByte != 0u) return -EIO;
            return 0;
        };

        // Raw ELF adl_xoc::on_pushButton_7_clicked (0x6cd160): apply loaded P-ratio, E-ratio, Ring ratio.
        if (state_.pRatio > 0) {
            const ActionStatus pin = patchitIn(*bus, *vrm6926, core0TempC);
            st.opsLog.insert(st.opsLog.end(), pin.opsLog.begin(), pin.opsLog.end());
            if (pin.error != 0) { st.error = pin.error; return st; }

            const std::uint8_t pByte = static_cast<std::uint8_t>(state_.pRatio & 0xff);
            int opErr = bus->msrWrite(0u, kMsrTurboRatioLimit, fillEightBytes(pByte));
            if (opErr == 0) {
                const OcmbResult g10 = mb.transact(0u, 0x80000010u, 0u, true, false, mode, true);
                if (g10.unboundedSpinWitnessed) st.addQuirk("Q11");
                opErr = g10.error;
                if (opErr == 0) {
                    const std::uint32_t next11 = (g10.data & 0xffffff00u) | static_cast<std::uint32_t>(pByte);
                    const OcmbResult s11 = mb.transact(0u, 0x80000011u, next11, true, false, mode, true);
                    if (s11.unboundedSpinWitnessed) st.addQuirk("Q11");
                    opErr = s11.error;
                }
            }
            if (opErr == 0) {
                bool wroteAnyP = false;
                if (cores && !cores->empty()) {
                    for (std::size_t ci = 0; ci < cores->size(); ++ci) {
                        if (!(*cores)[ci].isPCore) continue;
                        wroteAnyP = true;
                        opErr = writePerCoreRatio1c1d((*cores)[ci].cpuIndex, pByte);
                        if (opErr != 0) break;
                    }
                }
                if (opErr == 0 && !wroteAnyP) {
                    opErr = writePerCoreRatio1c1d(0u, pByte);
                }
            }
            const ActionStatus pout = patchitOut(*bus, *vrm6926);
            st.opsLog.insert(st.opsLog.end(), pout.opsLog.begin(), pout.opsLog.end());
            if (opErr != 0) { st.error = opErr; return st; }
            if (pout.error != 0) { st.error = pout.error; return st; }
            st.opsLog.push_back("adl_load_p_ratio=" + std::to_string(state_.pRatio));
        }

        if (state_.eRatio > 0) {
            const ActionStatus pin = patchitIn(*bus, *vrm6926, core0TempC);
            st.opsLog.insert(st.opsLog.end(), pin.opsLog.begin(), pin.opsLog.end());
            if (pin.error != 0) { st.error = pin.error; return st; }

            const std::uint8_t eByte = static_cast<std::uint8_t>(state_.eRatio & 0xff);
            int opErr = bus->msrWrite(0u, kMsrAtomTurboLimit, fillEightBytes(eByte));
            if (opErr == 0 && cores && !cores->empty()) {
                for (std::size_t ci = 0; ci < cores->size(); ++ci) {
                    if ((*cores)[ci].isPCore) continue;
                    opErr = writePerCoreRatio1c1d((*cores)[ci].cpuIndex, eByte);
                    if (opErr != 0) break;
                }
            }
            if (opErr == 0) {
                const OcmbResult avxRes =
                    mb.transact(0u, 0x8000001bu, 0x00000400u,
                                mode == ExecutionMode::SafeHardwareWrite, false, mode, false);
                opErr = avxRes.error;
            }
            const ActionStatus pout = patchitOut(*bus, *vrm6926);
            st.opsLog.insert(st.opsLog.end(), pout.opsLog.begin(), pout.opsLog.end());
            if (opErr != 0) { st.error = opErr; return st; }
            if (pout.error != 0) { st.error = pout.error; return st; }
            st.opsLog.push_back("adl_load_e_ratio=" + std::to_string(state_.eRatio));
        }

        if (state_.ringRatio > 0) {
            const ActionStatus pin = patchitIn(*bus, *vrm6926, core0TempC);
            st.opsLog.insert(st.opsLog.end(), pin.opsLog.begin(), pin.opsLog.end());
            if (pin.error != 0) { st.error = pin.error; return st; }

            int opErr = writeRingDownbinDisable(mb, true, mode, st);
            if (opErr == 0) {
                const std::uint8_t rByte = static_cast<std::uint8_t>(state_.ringRatio & 0x7f);
                opErr = writeUfsMinMaxRatioMsr(*bus, 0u, rByte, rByte);
            }
            const ActionStatus pout = patchitOut(*bus, *vrm6926);
            st.opsLog.insert(st.opsLog.end(), pout.opsLog.begin(), pout.opsLog.end());
            if (opErr != 0) { st.error = opErr; return st; }
            if (pout.error != 0) { st.error = pout.error; return st; }
            st.opsLog.push_back("adl_load_ring_ratio=" + std::to_string(state_.ringRatio));
        }
    }
    return st;
}

// --- 1.2 arl_xoc ---

ActionStatus ArlXocController::init(R8LowLevelBus &bus, R8VrmController &vrmParent,
                                    ExecutionMode mode) {
    ActionStatus st;
    const int genRc = r8RequireIntelGen(bus, kIntelGenArl);
    if (genRc != 0) { st.error = genRc; return st; }
    int rc = bus.msrWrite(0u, kMsrHwpEnable, 1ULL);
    if (rc != 0) { st.error = rc; return st; }

    OcmbMailbox mb(bus);
    rc = writeLegacyMiscFlagsDisable(mb, mode, st);
    if (rc != 0) { st.error = rc; return st; }

    const OcmbResult granRes = mb.transact(0u, 0x80000026u, 0u, true, false, mode, true);
    if (granRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (granRes.error != 0) { st.error = granRes.error; return st; }
    granularStepMhz_ = granularStepSizeFromCode(granRes.data & 7u);

    for (unsigned dom = 0u; dom <= 7u; ++dom) {
        rc = writeMaxVoltageLimitDomain(mb, dom, kMaxVoltageLimitMv, mode, st);
        if (rc != 0) { st.error = rc; return st; }
    }

    rc = bus.msrWrite(0u, kMsrPerfCtl, 0ULL);
    if (rc != 0) { st.error = rc; return st; }

    const R8VrmTransferResult rd = vrmParent.readWord(kVrmRegVcoreMv);
    if (rd.error != 0) { st.error = rd.error; return st; }
    state_.vcoreMv = static_cast<int>(rd.rawValue);
    initialized_ = true;
    st.opsLog.push_back("arl_xoc_init_vrm=0x078a");
    return st;
}

ActionStatus ArlXocController::stepBigCoreRatio(R8LowLevelBus &bus,
                                                const std::vector<CoreDescriptor> &cores,
                                                int stepSign, ExecutionMode mode) {
    ActionStatus st;
    if (stepSign == 0) return st;
    const double stepRatio = granularStepMhz_ / 100.0;
    const double nextRatio = state_.pRatio + (stepSign > 0 ? stepRatio : -stepRatio);
    if (mode == ExecutionMode::SafeHardwareWrite && (nextRatio < 1.0 || nextRatio > 120.0)) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenArl);
    if (genRc != 0) { st.error = genRc; return st; }
    const int ceilInt = static_cast<int>(std::ceil(nextRatio));
    const double minusMhz = std::max(0.0, (static_cast<double>(ceilInt) - nextRatio) * 100.0);

    for (std::size_t i = 0; i < cores.size(); ++i) {
        if (!cores[i].isPCore) continue;
        const ActionStatus gs =
            setGranularFrequencyMinus(bus, cores[i].cpuIndex, false, 0u, minusMhz, mode);
        if (gs.error != 0) { st.error = gs.error; return st; }
        for (std::size_t q = 0; q < gs.quirksTriggered.size(); ++q) {
            st.addQuirk(gs.quirksTriggered[q].c_str());
        }
    }
    const int rc = bus.msrWrite(0u, kMsrTurboRatioLimit,
                                fillEightBytes(static_cast<std::uint8_t>(ceilInt & 0xff)));
    if (rc != 0) { st.error = rc; return st; }
    state_.pRatio = nextRatio;
    st.opsLog.push_back("arl_p_ratio=" + formatFixed(nextRatio, 2));
    return st;
}

ActionStatus ArlXocController::stepSmallCoreRatio(R8LowLevelBus &bus, int delta) {
    ActionStatus st;
    const double nextRatio = state_.eRatio + static_cast<double>(delta);
    if (nextRatio < 1.0 || nextRatio > 120.0) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenArl);
    if (genRc != 0) { st.error = genRc; return st; }
    const int rc = bus.msrWrite(0u, kMsrAtomTurboLimit,
                                fillEightBytes(static_cast<std::uint8_t>(static_cast<int>(nextRatio) & 0xff)));
    if (rc != 0) { st.error = rc; return st; }
    state_.eRatio = nextRatio;
    st.opsLog.push_back("arl_e_ratio=" + formatFixed(nextRatio, 2));
    return st;
}

ActionStatus ArlXocController::stepRingRatio(R8LowLevelBus &bus, int delta, ExecutionMode mode) {
    ActionStatus st;
    const int nextRatio = state_.ringRatio + delta;
    if (mode == ExecutionMode::SafeHardwareWrite && (nextRatio < 1 || nextRatio > 120)) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenArl);
    if (genRc != 0) { st.error = genRc; return st; }
    OcmbMailbox mb(bus);
    const OcmbResult getRes = mb.transact(0u, 0x80000210u, 0u, true, false, mode, true);
    if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (getRes.error != 0) { st.error = getRes.error; return st; }
    const std::uint32_t base = (getRes.data == 0u) ? kRingFallbackTemplate : getRes.data;
    const std::uint32_t nextEax = (base & 0xffffff00u) | static_cast<std::uint32_t>(nextRatio & 0xff);
    const OcmbResult setRes = mb.transact(0u, 0x80000211u, nextEax, true, false, mode, true);
    if (setRes.error != 0) { st.error = setRes.error; return st; }

    const std::uint8_t rByte = static_cast<std::uint8_t>(nextRatio & 0x7f);
    const int rc = writeUfsMinMaxRatioMsr(bus, 0u, rByte, rByte);
    if (rc != 0) { st.error = rc; return st; }
    state_.ringRatio = nextRatio;
    st.opsLog.push_back("arl_ring_ratio=" + std::to_string(nextRatio));
    return st;
}

ActionStatus ArlXocController::applyVoltages(R8LowLevelBus &bus, R8VrmController &vrmParent,
                                             R8SmbusI2cTransport &ecSmbus,
                                             const std::vector<CoreDescriptor> &cores,
                                             const ArlXocVoltageInputs &in,
                                             ExecutionMode mode) {
    ActionStatus st;
    const int genRc = r8RequireIntelGen(bus, kIntelGenArl);
    if (genRc != 0) { st.error = genRc; return st; }
    OcmbMailbox mb(bus);

    if (!trimWhitespace(in.vcoreIn).empty()) {
        int mv = 0;
        if (mode == ExecutionMode::SafeHardwareWrite) {
            if (!parseStrictInt(in.vcoreIn, mv) || mv < 0 || mv > 3000) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            mv = parseReplayInt(in.vcoreIn);
        }
        const R8VrmTransferResult wr =
            vrmParent.writeWord(kVrmRegVcoreMv, static_cast<std::uint16_t>(mv));
        if (wr.error != 0) { st.error = wr.error; return st; }
        state_.vcoreMv = mv;
        st.opsLog.push_back("arl_vcore=" + std::to_string(mv));
    }

    if (!trimWhitespace(in.pcoreV).empty()) {
        int pMv = 0;
        if (mode == ExecutionMode::SafeHardwareWrite) {
            if (!parseStrictInt(in.pcoreV, pMv) || pMv < 0 || pMv > 3000) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            pMv = parseReplayInt(in.pcoreV);
        }
        for (std::size_t i = 0; i < cores.size(); ++i) {
            if (!cores[i].isPCore) continue;
            const int rc = writePerCoreOcmbVoltage(mb, cores[i].cpuIndex, pMv, true, mode, st);
            if (rc != 0) { st.error = rc; return st; }
        }
        state_.pcoreMv = pMv;
        st.opsLog.push_back("arl_pcore_v=" + std::to_string(pMv));
    }

    // Q04: ELF checked lineEdit_3 (ECoreV) non-empty, then mistakenly read lineEdit_2 (PCoreV)
    // and looped over core_type == 1 (P-cores) a second time!
    if (!trimWhitespace(in.ecoreV).empty()) {
        if (mode == ExecutionMode::FaithfulElfReplay) {
            st.addQuirk("Q04");
            const int copiedPMv = parseReplayInt(in.pcoreV);
            for (std::size_t i = 0; i < cores.size(); ++i) {
                if (!cores[i].isPCore) continue; // Replays ELF bug: writes P-cores again!
                const int rc = writePerCoreOcmbVoltage(mb, cores[i].cpuIndex, copiedPMv, true, mode, st);
                if (rc != 0) { st.error = rc; return st; }
            }
            st.opsLog.push_back("arl_q04_replayed_pcore_v=" + std::to_string(copiedPMv));
        } else {
            int eMv = 0;
            if (!parseStrictInt(in.ecoreV, eMv) || eMv < 0 || eMv > 3000) {
                st.error = -EINVAL;
                return st;
            }
            for (std::size_t i = 0; i < cores.size(); ++i) {
                if (cores[i].isPCore) continue; // FIXED: targets E-cores (type == 0)!
                const int rc = writePerCoreOcmbVoltage(mb, cores[i].cpuIndex, eMv, true, mode, st);
                if (rc != 0) { st.error = rc; return st; }
            }
            state_.ecoreMv = eMv;
            st.opsLog.push_back("arl_ecore_v=" + std::to_string(eMv));
        }
    }

    if (!trimWhitespace(in.v1p8Cpu).empty()) {
        int mv1p8 = 0;
        if (mode == ExecutionMode::SafeHardwareWrite) {
            if (!parseStrictInt(in.v1p8Cpu, mv1p8)) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            mv1p8 = parseReplayInt(in.v1p8Cpu);
        }
        std::uint8_t enc = 0u;
        const int erc = encodeEcSmbus1p8V(mv1p8, enc, mode);
        if (erc != 0) { st.error = erc; return st; }
        const int wrc = ecSmbus.writeByte(kEcSmbus1p8Addr, kEcSmbus1p8Cmd, enc);
        if (wrc != 0) { st.error = wrc; return st; }
        state_.ec1p8Mv = mv1p8;
        st.opsLog.push_back("arl_ec_1p8=" + std::to_string(mv1p8) +
                            "_enc=" + std::to_string(static_cast<unsigned>(enc)));
    }

    if (!trimWhitespace(in.ringV).empty()) {
        int rMv = 0;
        if (mode == ExecutionMode::SafeHardwareWrite) {
            if (!parseStrictInt(in.ringV, rMv) || rMv < 0 || rMv > 3000) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            rMv = parseReplayInt(in.ringV);
        }
        const int rc = writeRingOcmbVoltage(mb, rMv, true, mode, st);
        if (rc != 0) { st.error = rc; return st; }
        state_.ringMv = rMv;
        st.opsLog.push_back("arl_ring_v=" + std::to_string(rMv));
    }

    return st;
}

ActionStatus ArlXocController::saveProfile(ProfileStore &store, const std::string &path) const {
    ActionStatus st;
    std::ostringstream oss;
    oss << state_.vcoreMv << '\n'
        << state_.pcoreMv << '\n'
        << state_.ecoreMv << '\n'
        << state_.ringMv << '\n'
        << state_.ec1p8Mv << '\n'
        << formatFixed(state_.pRatio, 2) << '\n'
        << formatFixed(state_.eRatio, 2) << '\n'
        << state_.ringRatio << '\n';
    const std::string text = oss.str();
    const std::vector<std::uint8_t> bytes(text.begin(), text.end());
    st.error = store.writeBytes(path, bytes);
    return st;
}

ActionStatus ArlXocController::loadProfile(ProfileStore &store, const std::string &path) {
    ActionStatus st;
    std::vector<std::uint8_t> bytes;
    const int rc = store.readBytes(path, bytes);
    if (rc != 0) { st.error = rc; return st; }
    const std::vector<std::string> lines = splitLines(std::string(bytes.begin(), bytes.end()));
    if (lines.size() < 8u) { st.error = -EINVAL; return st; }

    ArlXocProfile next;
    // Raw ELF arl_xoc::on_pushButton_7_clicked (0x51f960): all 8 lines parsed via toDouble().
    if (!parseStrictDoubleAsInt(lines[0], next.vcoreMv) ||
        !parseStrictDoubleAsInt(lines[1], next.pcoreMv) ||
        !parseStrictDoubleAsInt(lines[2], next.ecoreMv) ||
        !parseStrictDoubleAsInt(lines[3], next.ringMv) ||
        !parseStrictDoubleAsInt(lines[4], next.ec1p8Mv) ||
        !parseStrictDouble(lines[5], next.pRatio) ||
        !parseStrictDouble(lines[6], next.eRatio) ||
        !parseStrictDoubleAsInt(lines[7], next.ringRatio)) {
        st.error = -EINVAL;
        return st;
    }
    state_ = next;
    return st;
}

ActionStatus ArlXocController::loadProfile(ProfileStore &store, const std::string &path,
                                           R8LowLevelBus &bus, R8VrmController &vrmParent,
                                           R8SmbusI2cTransport &ecSmbus,
                                           const std::vector<CoreDescriptor> &cores,
                                           ExecutionMode mode) {
    ActionStatus st;
    const int genRc = r8RequireIntelGen(bus, kIntelGenArl);
    if (genRc != 0) { st.error = genRc; return st; }
    std::vector<std::uint8_t> bytes;
    const int rc = store.readBytes(path, bytes);
    if (rc != 0) { st.error = rc; return st; }
    const std::vector<std::string> lines = splitLines(std::string(bytes.begin(), bytes.end()));
    if (lines.size() < 8u) { st.error = -EINVAL; return st; }

    ArlXocProfile next;
    if (!parseStrictDoubleAsInt(lines[0], next.vcoreMv) ||
        !parseStrictDoubleAsInt(lines[1], next.pcoreMv) ||
        !parseStrictDoubleAsInt(lines[2], next.ecoreMv) ||
        !parseStrictDoubleAsInt(lines[3], next.ringMv) ||
        !parseStrictDoubleAsInt(lines[4], next.ec1p8Mv) ||
        !parseStrictDouble(lines[5], next.pRatio) ||
        !parseStrictDouble(lines[6], next.eRatio) ||
        !parseStrictDoubleAsInt(lines[7], next.ringRatio)) {
        st.error = -EINVAL;
        return st;
    }

    if (mode == ExecutionMode::SafeHardwareWrite) {
        if (next.vcoreMv < 0 || next.vcoreMv > 3000 ||
            next.pcoreMv < 0 || next.pcoreMv > 3000 ||
            next.ecoreMv < 0 || next.ecoreMv > 3000 ||
            next.ringMv < 0 || next.ringMv > 3000) {
            st.error = -ERANGE;
            return st;
        }
        std::uint8_t encCheck = 0u;
        if (encodeEcSmbus1p8V(next.ec1p8Mv, encCheck, mode) != 0) {
            st.error = -ERANGE;
            return st;
        }
        if (next.pRatio < 0.0 || (next.pRatio > 0.0 && (next.pRatio < 1.0 || next.pRatio > 120.0)) ||
            next.eRatio < 0.0 || (next.eRatio > 0.0 && (next.eRatio < 1.0 || next.eRatio > 120.0)) ||
            next.ringRatio < 0 || next.ringRatio > 120) {
            st.error = -ERANGE;
            return st;
        }
    }

    OcmbMailbox mb(bus);
    // Raw ELF 0x51f960 enables per-core override (OCMB 0x80000014/15 bit 3) before applying voltages/ratios.
    const int ovRc = writePerCoreOverrideEnable(mb, mode, st);
    if (ovRc != 0) { st.error = ovRc; return st; }

    ArlXocVoltageInputs vin;
    vin.vcoreIn = std::to_string(next.vcoreMv);
    vin.pcoreV = std::to_string(next.pcoreMv);
    vin.ecoreV = std::to_string(next.ecoreMv);
    vin.ringV = std::to_string(next.ringMv);
    vin.v1p8Cpu = std::to_string(next.ec1p8Mv);
    const ActionStatus vst = applyVoltages(bus, vrmParent, ecSmbus, cores, vin, mode);
    st.opsLog.insert(st.opsLog.end(), vst.opsLog.begin(), vst.opsLog.end());
    for (std::size_t q = 0; q < vst.quirksTriggered.size(); ++q) {
        st.addQuirk(vst.quirksTriggered[q].c_str());
    }
    if (vst.error != 0) { st.error = vst.error; return st; }

    const auto applyLoadedArlCoreRatio = [&](bool isECore, double targetRatio) -> int {
        if (targetRatio <= 0.0) return 0;
        const double clampedRatio = std::min(std::max(targetRatio, 1.0), 120.0);
        const int ceilInt = static_cast<int>(std::ceil(clampedRatio));
        const double minusMhz = std::max(0.0, (static_cast<double>(ceilInt) - clampedRatio) * 100.0);
        const std::uint8_t rByte = static_cast<std::uint8_t>(ceilInt & 0xff);

        for (std::size_t ci = 0; ci < cores.size(); ++ci) {
            if (isECore ? cores[ci].isPCore : !cores[ci].isPCore) continue;
            const ActionStatus gs =
                setGranularFrequencyMinus(bus, cores[ci].cpuIndex, false, 0u, minusMhz, mode);
            for (std::size_t q = 0; q < gs.quirksTriggered.size(); ++q) {
                st.addQuirk(gs.quirksTriggered[q].c_str());
            }
            if (gs.error != 0) return gs.error;

            // wrratio (OCMB 0x8000001c -> 0x8000001d)
            const OcmbResult g1c = mb.transact(cores[ci].cpuIndex, 0x8000001cu, 0u, true, false, mode, true);
            if (g1c.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (g1c.error != 0) return g1c.error;
            const OcmbResult s1d = mb.transact(cores[ci].cpuIndex, 0x8000001du,
                                               (g1c.data & 0xffffff00u) | static_cast<std::uint32_t>(rByte),
                                               true, false, mode, true);
            if (s1d.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (s1d.error != 0) return s1d.error;
            if (mode == ExecutionMode::SafeHardwareWrite && s1d.statusByte != 0u) return -EIO;

            // Per-core OC max ratio (OCMB 0x80000010 -> 0x80000011)
            const OcmbResult g10 = mb.transact(cores[ci].cpuIndex, 0x80000010u, 0u, true, false, mode, true);
            if (g10.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (g10.error != 0) return g10.error;
            const OcmbResult s11 = mb.transact(cores[ci].cpuIndex, 0x80000011u,
                                               (g10.data & 0xffffff00u) | static_cast<std::uint32_t>(rByte),
                                               true, false, mode, true);
            if (s11.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (s11.error != 0) return s11.error;
            if (mode == ExecutionMode::SafeHardwareWrite && s11.statusByte != 0u) return -EIO;
        }
        const int mrc = bus.msrWrite(0u, isECore ? kMsrAtomTurboLimit : kMsrTurboRatioLimit,
                                     fillEightBytes(rByte));
        if (mrc != 0) return mrc;
        st.opsLog.push_back(std::string(isECore ? "arl_load_e_ratio=" : "arl_load_p_ratio=") +
                            formatFixed(clampedRatio, 2));
        return 0;
    };

    if (next.pRatio > 0.0) {
        const int prc = applyLoadedArlCoreRatio(false, next.pRatio);
        if (prc != 0) { st.error = prc; return st; }
        state_.pRatio = next.pRatio;
    }
    if (next.eRatio > 0.0) {
        const int erc = applyLoadedArlCoreRatio(true, next.eRatio);
        if (erc != 0) { st.error = erc; return st; }
        state_.eRatio = next.eRatio;
    }
    if (next.ringRatio > 0) {
        const OcmbResult g210 = mb.transact(0u, 0x80000210u, 0u, true, false, mode, true);
        if (g210.unboundedSpinWitnessed) st.addQuirk("Q11");
        if (g210.error != 0) { st.error = g210.error; return st; }
        const std::uint32_t base = (g210.data == 0u) ? kRingFallbackTemplate : g210.data;
        const std::uint32_t next211 = (base & 0xffffff00u) | static_cast<std::uint32_t>(next.ringRatio & 0xff);
        const OcmbResult s211 = mb.transact(0u, 0x80000211u, next211, true, false, mode, true);
        if (s211.unboundedSpinWitnessed) st.addQuirk("Q11");
        if (s211.error != 0) { st.error = s211.error; return st; }
        if (mode == ExecutionMode::SafeHardwareWrite && s211.statusByte != 0u) {
            st.error = -EIO;
            return st;
        }
        const std::uint8_t rByte = static_cast<std::uint8_t>(next.ringRatio & 0x7f);
        const int rrc = writeUfsMinMaxRatioMsr(bus, 0u, rByte, rByte);
        if (rrc != 0) { st.error = rrc; return st; }
        state_.ringRatio = next.ringRatio;
        st.opsLog.push_back("arl_load_ring_ratio=" + std::to_string(next.ringRatio));
    }

    return st;
}

// --- 1.3 gnr_xoc ---

ActionStatus GnrXocController::init(R8LowLevelBus &bus, R8VrmController &vrmParent,
                                    ExecutionMode mode) {
    ActionStatus st;
    const int genRc = r8RequireIntelGen(bus, kIntelGenGnr);
    if (genRc != 0) { st.error = genRc; return st; }
    config_ = GnrXocR23Config();
    int rc = bus.msrWrite(0u, kMsrHwpEnable, 1ULL);
    if (rc != 0) { st.error = rc; return st; }
    rc = bus.msrWrite(0u, kMsrPerfCtl, 0ULL);
    if (rc != 0) { st.error = rc; return st; }
    OcmbMailbox mb(bus);
    // percoreoverride_en via OCMB 0x80000014/0x80000015 bit 3 (| 8u)
    rc = writePerCoreOverrideEnable(mb, mode, st);
    if (rc != 0) { st.error = rc; return st; }
    const R8VrmTransferResult rd = vrmParent.readWord(kVrmRegVcoreMv);
    if (rd.error != 0) { st.error = rd.error; return st; }
    initialized_ = true;
    st.opsLog.push_back("gnr_xoc_init_vrm=0x078c");
    return st;
}

ActionStatus GnrXocController::stepCoreRatio(R8LowLevelBus &bus,
                                             const std::vector<CoreDescriptor> &cores,
                                             int delta, ExecutionMode mode) {
    ActionStatus st;
    const int nextRatio = coreRatio_ + delta;
    if (mode == ExecutionMode::SafeHardwareWrite && (nextRatio < 1 || nextRatio > 120)) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenGnr);
    if (genRc != 0) { st.error = genRc; return st; }
    OcmbMailbox mb(bus);
    for (std::size_t i = 0; i < cores.size(); ++i) {
        const OcmbResult getRes = mb.transact(cores[i].cpuIndex, 0x80000010u, 0u, true, false, mode, true);
        if (getRes.error != 0) { st.error = getRes.error; return st; }
        const std::uint32_t eax = (getRes.data & 0xffffff00u) | static_cast<std::uint32_t>(nextRatio & 0xff);
        const OcmbResult setRes = mb.transact(cores[i].cpuIndex, 0x80000011u, eax, true, false, mode, true);
        if (setRes.error != 0) { st.error = setRes.error; return st; }
    }
    const int rc = bus.msrWrite(0u, kMsrTurboRatioLimit,
                                fillEightBytes(static_cast<std::uint8_t>(nextRatio & 0xff)));
    if (rc != 0) { st.error = rc; return st; }
    coreRatio_ = nextRatio;
    st.opsLog.push_back("gnr_core_ratio=" + std::to_string(nextRatio));
    return st;
}

ActionStatus GnrXocController::stepRingRatio(R8LowLevelBus &bus, PlatformMemCfgSeam &memCfg,
                                             int delta, unsigned ccdCount, ExecutionMode mode) {
    ActionStatus st;
    const int nextRatio = ringRatio_ + delta;
    if (mode == ExecutionMode::SafeHardwareWrite && (nextRatio < 1 || nextRatio > 120)) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenGnr);
    if (genRc != 0) { st.error = genRc; return st; }
    OcmbMailbox mb(bus);
    const OcmbResult getRes = mb.transact(0u, 0x80000210u, 0u, true, false, mode, true);
    if (getRes.error != 0) { st.error = getRes.error; return st; }
    const std::uint32_t base = (getRes.data == 0u) ? 0x00020300u : getRes.data;
    const std::uint32_t eax = (base & 0xffffff00u) | static_cast<std::uint32_t>(nextRatio & 0xff);
    const OcmbResult setRes = mb.transact(0u, 0x80000211u, eax, true, false, mode, true);
    if (setRes.error != 0) { st.error = setRes.error; return st; }

    const std::uint8_t r8 = static_cast<std::uint8_t>(nextRatio & 0xff);
    for (unsigned ccd = 0u; ccd < ccdCount; ++ccd) {
        const int rc = memCfg.setUfsMinMaxRatio(ccd, r8, r8);
        if (rc != 0) { st.error = rc; return st; }
    }
    ringRatio_ = nextRatio;
    st.opsLog.push_back("gnr_ring_ratio=" + std::to_string(nextRatio));
    return st;
}

ActionStatus GnrXocController::applyManualVoltages(R8LowLevelBus &bus, R8VrmController &vrmParent,
                                                   const std::vector<CoreDescriptor> &cores,
                                                   const GnrXocManualVoltages &v,
                                                   ExecutionMode mode) {
    ActionStatus st;
    if (mode == ExecutionMode::SafeHardwareWrite) {
        if (v.applyVcore && v.vcoreMv < 0) {
            st.error = -EINVAL;
            return st;
        }
        if (v.applyPerCore && (v.perCoreMv < 0 || v.perCoreMv > 3000)) {
            st.error = -ERANGE;
            return st;
        }
        if (v.applyRing && (v.ringMv < 0 || v.ringMv > 3000)) {
            st.error = -ERANGE;
            return st;
        }
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenGnr);
    if (genRc != 0) { st.error = genRc; return st; }
    if (v.applyVcore) {
        const int clamped = std::min(v.vcoreMv, kMaxVcoreMv);
        const R8VrmTransferResult wr =
            vrmParent.writeWord(kVrmRegVcoreMv, static_cast<std::uint16_t>(clamped));
        if (wr.error != 0) { st.error = wr.error; return st; }
        st.opsLog.push_back("gnr_vcore_clamped=" + std::to_string(clamped));
    }
    OcmbMailbox mb(bus);
    if (v.applyPerCore) {
        for (std::size_t i = 0; i < cores.size(); ++i) {
            const int rc = writePerCoreOcmbVoltage(mb, cores[i].cpuIndex, v.perCoreMv, true, mode, st);
            if (rc != 0) { st.error = rc; return st; }
        }
        st.opsLog.push_back("gnr_percore_v=" + std::to_string(v.perCoreMv));
    }
    if (v.applyRing) {
        const int rc = writeRingOcmbVoltage(mb, v.ringMv, true, mode, st);
        if (rc != 0) { st.error = rc; return st; }
        st.opsLog.push_back("gnr_ring_v=" + std::to_string(v.ringMv));
    }
    return st;
}

double GnrXocController::predictMinus110CR23Voltage(double freqMhz, double fusedRatio,
                                                    double fusedVidMv, double optimismScale,
                                                    double lowThreshMhz, double midThreshMhz,
                                                    ExecutionMode mode,
                                                    int &branchUsedOut, int &errorOut,
                                                    bool &q08WitnessedOut) {
    branchUsedOut = 0;
    errorOut = 0;
    q08WitnessedOut = false;

    if (mode == ExecutionMode::SafeHardwareWrite) {
        if (!std::isfinite(freqMhz) || !std::isfinite(fusedRatio) ||
            !std::isfinite(fusedVidMv) || !std::isfinite(optimismScale) ||
            !std::isfinite(lowThreshMhz) || !std::isfinite(midThreshMhz) ||
            optimismScale <= 0.0 || lowThreshMhz > midThreshMhz) {
            errorOut = -EINVAL;
            return 0.0;
        }
    }

    const double df = freqMhz - fusedRatio * 100.0;
    const double lin1 = 0.243361436 * df - 86.7264035;
    const double scale = (optimismScale != 0.0) ? (100.0 / optimismScale) : 1.0;

    if (mode == ExecutionMode::FaithfulElfReplay) {
        // Exact ELF Q08 behavior (0x583d6d..0x583db2):
        // if (f <= 5500.0) -> branch 1; else if (f > 5500.0) -> branch 2; else (NaN only!) -> branch 3.
        if (freqMhz <= 5500.0) {
            branchUsedOut = 1;
            return (lin1 + fusedVidMv) * scale;
        }
        if (freqMhz > 5500.0) {
            branchUsedOut = 2;
            if (freqMhz > midThreshMhz) q08WitnessedOut = true;
            return (lin1 + 20.0 + fusedVidMv) * scale;
        }
        branchUsedOut = 3;
        q08WitnessedOut = true;
        const double lin2 = 0.482749456 * df - 121.6181811;
        return (0.5 * (lin2 + lin1) + fusedVidMv - 30.0) * scale;
    }

    // SafeHardwareWrite: Q08 fixed -- finite-only inputs + reachable 3rd curve threshold > midThreshMhz.
    if (freqMhz <= lowThreshMhz) {
        branchUsedOut = 1;
        return (lin1 + fusedVidMv) * scale;
    }
    if (freqMhz <= midThreshMhz) {
        branchUsedOut = 2;
        return (lin1 + 20.0 + fusedVidMv) * scale;
    }
    branchUsedOut = 3;
    const double lin2 = 0.482749456 * df - 121.6181811;
    return (0.5 * (lin2 + lin1) + fusedVidMv - 30.0) * scale;
}

GnrXocR23Result GnrXocController::applyMinus110CR23Config(R8LowLevelBus &bus,
                                                          const std::vector<CoreDescriptor> &cores,
                                                          const GnrXocR23Config &cfg,
                                                          ExecutionMode mode) {
    static constexpr int kSearchStartFreqMhz = 3000;
    static constexpr int kSearchStepFreqMhz  = 100;
    static constexpr int kMaxSearchFreqMhz   = 20000;

    GnrXocR23Result res;
    if (cores.empty()) {
        res.status.error = -EINVAL;
        return res;
    }
    if (mode == ExecutionMode::SafeHardwareWrite) {
        if (!std::isfinite(cfg.optimismScale) || cfg.optimismScale <= 0.0 ||
            !std::isfinite(cfg.lowCurveThresholdMhz) || !std::isfinite(cfg.midCurveThresholdMhz) ||
            cfg.lowCurveThresholdMhz > cfg.midCurveThresholdMhz ||
            cfg.maxVoltageMv <= 0 || cfg.minFreqMhz <= 0 ||
            cfg.maxFreqMhz < cfg.minFreqMhz || cfg.maxFreqMhz > kMaxSearchFreqMhz) {
            res.status.error = -EINVAL;
            return res;
        }
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenGnr);
    if (genRc != 0) {
        res.status.error = genRc;
        return res;
    }

    // Raw ELF gnr_xoc::on_pushButton_3_clicked (0x583960): pre-drop Wr1AD(0x23) before per-core writes.
    int rc = bus.msrWrite(0u, kMsrTurboRatioLimit, fillEightBytes(0x23u));
    if (rc != 0) { res.status.error = rc; return res; }

    OcmbMailbox mb(bus);
    int maxSelectedRatio = 1;
    const int loopMaxFreqMhz = std::min(cfg.maxFreqMhz, kMaxSearchFreqMhz);

    for (std::size_t i = 0; i < cores.size(); ++i) {
        const CoreDescriptor &core = cores[i];
        double chosenFreq = static_cast<double>(cfg.minFreqMhz);
        double chosenVolt = 0.0;
        int chosenBranch = 1;
        bool foundWithinBudget = false;

        // Bounded integer induction variable (SA-03: eliminates float loop counter & DoS).
        for (int freqMhz = kSearchStartFreqMhz; freqMhz <= loopMaxFreqMhz;
             freqMhz += kSearchStepFreqMhz) {
            const double f = static_cast<double>(freqMhz);
            int branch = 0;
            int perr = 0;
            bool q08 = false;
            const double vPred = predictMinus110CR23Voltage(
                f, static_cast<double>(core.fusedRatio), core.fusedVidMv,
                cfg.optimismScale, cfg.lowCurveThresholdMhz, cfg.midCurveThresholdMhz,
                mode, branch, perr, q08);
            if (q08) res.status.addQuirk("Q08");
            if (perr != 0) {
                res.status.error = perr;
                return res;
            }
            if (vPred <= static_cast<double>(cfg.maxVoltageMv)) {
                chosenFreq = f;
                chosenVolt = vPred;
                chosenBranch = branch;
                foundWithinBudget = true;
            } else {
                break;
            }
        }
        if (!foundWithinBudget || chosenFreq < static_cast<double>(cfg.minFreqMhz)) {
            chosenFreq = static_cast<double>(cfg.minFreqMhz);
            int branch = 0;
            int perr = 0;
            bool q08 = false;
            chosenVolt = predictMinus110CR23Voltage(
                chosenFreq, static_cast<double>(core.fusedRatio), core.fusedVidMv,
                cfg.optimismScale, cfg.lowCurveThresholdMhz, cfg.midCurveThresholdMhz,
                mode, branch, perr, q08);
            if (q08) res.status.addQuirk("Q08");
            if (perr != 0) {
                res.status.error = perr;
                return res;
            }
            chosenBranch = branch;
        }

        const int targetRatio = std::max(1, std::min(255, static_cast<int>(chosenFreq / 100.0)));
        if (targetRatio > maxSelectedRatio) maxSelectedRatio = targetRatio;
        const int ocmbRatio =
            std::min(255, std::max(static_cast<int>(core.fusedRatio) + 1, targetRatio));

        const double boundedVolt = std::isfinite(chosenVolt)
            ? std::min(std::max(chosenVolt, 0.0), static_cast<double>(cfg.maxVoltageMv))
            : 0.0;
        const int vWriteMv = static_cast<int>(std::llround(boundedVolt));
        const OcmbResult getRes = mb.transact(core.cpuIndex, 0x80000010u, 0u, true, false, mode, true);
        if (getRes.unboundedSpinWitnessed) res.status.addQuirk("Q11");
        if (getRes.error != 0) { res.status.error = getRes.error; return res; }
        const std::uint32_t eax =
            (getRes.data & 0xffe00000u) |
            static_cast<std::uint32_t>(ocmbRatio & 0xff) |
            ((encodeOcmbVid(vWriteMv) & 0xfffu) << 8) |
            NvlXocController::kOverrideModeBit;
        const OcmbResult setRes = mb.transact(core.cpuIndex, 0x80000011u, eax, true, false, mode, true);
        if (setRes.unboundedSpinWitnessed) res.status.addQuirk("Q11");
        if (setRes.error != 0) { res.status.error = setRes.error; return res; }
        if (mode == ExecutionMode::SafeHardwareWrite && setRes.statusByte != 0u) {
            res.status.error = -EIO;
            return res;
        }

        // wrratio (OCMB 0x8000001c -> 0x8000001d, Q11-bounded).
        const OcmbResult get1c = mb.transact(core.cpuIndex, 0x8000001cu, 0u, true, false, mode, true);
        if (get1c.unboundedSpinWitnessed) res.status.addQuirk("Q11");
        if (get1c.error != 0) { res.status.error = get1c.error; return res; }
        const std::uint32_t eax1d =
            (get1c.data & 0xffffff00u) | static_cast<std::uint32_t>(ocmbRatio & 0xff);
        const OcmbResult set1d = mb.transact(core.cpuIndex, 0x8000001du, eax1d, true, false, mode, true);
        if (set1d.unboundedSpinWitnessed) res.status.addQuirk("Q11");
        if (set1d.error != 0) { res.status.error = set1d.error; return res; }
        if (mode == ExecutionMode::SafeHardwareWrite && set1d.statusByte != 0u) {
            res.status.error = -EIO;
            return res;
        }

        // wr_pc_hwp_ratio via MSR 0x774: RMW bits [15:0] (min & max), preserving [63:16] (EPP/desired).
        std::uint64_t curHwp = 0ULL;
        int hrc = bus.msrRead(core.cpuIndex, kMsrHwpRequest, curHwp);
        if (hrc != 0) { res.status.error = hrc; return res; }
        const std::uint64_t r8 = static_cast<std::uint64_t>(targetRatio & 0xff);
        const std::uint64_t hwp = (curHwp & ~0xffffULL) | r8 | (r8 << 8);
        hrc = bus.msrWrite(core.cpuIndex, kMsrHwpRequest, hwp);
        if (hrc != 0) { res.status.error = hrc; return res; }

        GnrXocR23CoreSelection sel;
        sel.cpuIndex = core.cpuIndex;
        sel.selectedRatio = targetRatio;
        sel.predictedVoltageMv = chosenVolt;
        sel.curveBranchUsed = chosenBranch;
        res.selections.push_back(sel);
    }

    rc = bus.msrWrite(0u, kMsrTurboRatioLimit,
                      fillEightBytes(static_cast<std::uint8_t>(maxSelectedRatio & 0xff)));
    if (rc != 0) { res.status.error = rc; return res; }
    const std::uint64_t perfCtl = static_cast<std::uint64_t>(maxSelectedRatio & 0xff) << 8;
    for (std::size_t i = 0; i < cores.size(); ++i) {
        rc = bus.msrWrite(cores[i].cpuIndex, kMsrPerfCtl, perfCtl);
        if (rc != 0) { res.status.error = rc; return res; }
    }

    ++xocSetEmitCount_;
    res.xocSetEmitted = true;
    if (onXocSet_) onXocSet_();
    res.status.dialogShown = true;
    res.status.dialogTitle = "Write";
    res.status.dialogBody = "Applied!";
    return res;
}

// --- 1.4 nvl_xoc (R8 CHANGED: 7 semantic diffs) ---

std::uint16_t NvlXocController::selectVrmParentId(int checkVrmCode) {
    return (checkVrmCode == kCheckVrmAltCode) ? kVrmIdAlt : kVrmIdDefault;
}

ActionStatus NvlXocController::init(R8LowLevelBus &bus, R8VrmController &vrmParent,
                                    PlatformMemCfgSeam &memCfg, int checkVrmCode,
                                    ExecutionMode mode) {
    ActionStatus st;
    const int genRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (genRc != 0) { st.error = genRc; return st; }
    selectedVrmId_ = selectVrmParentId(checkVrmCode);

    int rc = bus.msrWrite(0u, kMsrHwpEnable, 1ULL);
    if (rc != 0) { st.error = rc; return st; }

    OcmbMailbox mb(bus);
    rc = writeLegacyMiscFlagsDisable(mb, mode, st);
    if (rc != 0) { st.error = rc; return st; }

    rc = memCfg.maxOutAllLimits();
    if (rc != 0) { st.error = rc; return st; }

    const OcmbResult granRes = mb.transact(0u, 0x80000026u, 0u, true, false, mode, true);
    if (granRes.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (granRes.error != 0) { st.error = granRes.error; return st; }
    granularStepMhz_ = granularStepSizeFromCode(granRes.data & 7u);

    // Domains 0..8 -> 1620 mV (0x654)
    for (unsigned dom = 0u; dom <= 8u; ++dom) {
        rc = writeMaxVoltageLimitDomain(mb, dom, kMaxVoltageLimitMv, mode, st);
        if (rc != 0) { st.error = rc; return st; }
    }

    rc = bus.msrWrite(0u, kMsrPerfCtl, 0ULL);
    if (rc != 0) { st.error = rc; return st; }

    // percoreoverride_en via OCMB 0x80000014/0x80000015 bit 3 (| 8u)
    rc = writePerCoreOverrideEnable(mb, mode, st);
    if (rc != 0) { st.error = rc; return st; }

    int vcoreMv = 0;
    const ActionStatus rfs = refresh(vrmParent, vcoreMv);
    if (rfs.error != 0) { st.error = rfs.error; return st; }

    initialized_ = true;
    st.opsLog.push_back("nvl_vrm_parent=" + formatHex32(selectedVrmId_));
    return st;
}

ActionStatus NvlXocController::refresh(R8VrmController &vrmParent, int &vcoreMvOut) {
    ActionStatus st;
    vcoreMvOut = 0;
    const R8VrmTransferResult rd = vrmParent.readWord(kVrmRegVcoreMv);
    if (rd.error != 0) {
        st.error = rd.error;
        return st;
    }
    vcoreMvOut = static_cast<int>(rd.rawValue);
    state_.vcoreMv = vcoreMvOut;
    return st;
}

ActionStatus NvlXocController::refresh(R8LowLevelBus &bus, R8VrmController &vrmParent,
                                       R8SmbusI2cTransport &ecSmbus,
                                       const std::vector<CoreDescriptor> &cores,
                                       unsigned ccdCount, ExecutionMode mode) {
    ActionStatus st;
    const int genRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (genRc != 0) { st.error = genRc; return st; }
    int vcoreMv = 0;
    st = refresh(vrmParent, vcoreMv);
    if (st.error != 0) return st;

    std::uint8_t raw1p8 = 0u;
    if (ecSmbus.readByte(kEcSmbus1p8Addr, kEcSmbus1p8Cmd, raw1p8) == 0) {
        state_.ec1p8Mv = decodeEcSmbus1p8V(raw1p8);
    }

    OcmbMailbox mb(bus);
    // P-core TRL (0x1AD), granular minus, and OCMB voltage readback
    const CoreDescriptor *firstP = nullptr;
    const CoreDescriptor *firstE = nullptr;
    for (std::size_t i = 0; i < cores.size(); ++i) {
        if (cores[i].isPCore && !firstP) firstP = &cores[i];
        if (!cores[i].isPCore && !firstE) firstE = &cores[i];
    }

    std::uint64_t msr1ad = 0ULL;
    if (bus.msrRead(0u, kMsrTurboRatioLimit, msr1ad) == 0) {
        double pRatio = static_cast<double>(msr1ad & 0xffu);
        if (firstP) {
            double granMinus = 0.0;
            if (readGranularFrequencyMinus(bus, firstP->cpuIndex, true, firstP->physId,
                                           granMinus, mode) == 0) {
                pRatio = std::max(0.0, pRatio - granMinus / 100.0);
            }
            const OcmbResult pRes = mb.transactNvlCore(
                firstP->cpuIndex, firstP->physId, 0x80000010u, 0u, true, mode, true);
            if (pRes.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (pRes.error == 0) {
                const int pVid = decodeOcmbVid((pRes.data >> 8) & 0xfffu);
                if (pVid > 0) state_.pcoreMv = pVid;
            }
        }
        if (pRatio > 0.0) state_.pRatio = pRatio;
    }

    std::uint64_t msr650 = 0ULL;
    if (bus.msrRead(0u, kMsrAtomTurboLimit, msr650) == 0) {
        double eRatio = static_cast<double>(msr650 & 0xffu);
        if (firstE) {
            double granMinus = 0.0;
            if (readGranularFrequencyMinus(bus, firstE->cpuIndex, true, firstE->physId,
                                           granMinus, mode) == 0) {
                eRatio = std::max(0.0, eRatio - granMinus / 100.0);
            }
            const OcmbResult eRes = mb.transactNvlCore(
                firstE->cpuIndex, firstE->physId, 0x80000010u, 0u, true, mode, true);
            if (eRes.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (eRes.error == 0) {
                const int eVid = decodeOcmbVid((eRes.data >> 8) & 0xfffu);
                if (eVid > 0) state_.ecoreMv = eVid;
            }
        }
        if (eRatio > 0.0) state_.eRatio = eRatio;
    }

    // Ring ratio (MSR 0x620 on CCD0 rep CPU) & Ring OCMB 0x80000210 tile-routed voltage
    const unsigned ringCpu0 = representativeCpuForCcd(cores, 0u);
    std::uint64_t msr620 = 0ULL;
    if (bus.msrRead(ringCpu0, kMsrUncoreRatioLimit, msr620) == 0) {
        const int rRatio = static_cast<int>(msr620 & 0x7fu);
        if (rRatio > 0) {
            state_.ringRatio = rRatio;
            label14Text_ = std::to_string(rRatio);
        }
    }
    const unsigned loops = std::max(1u, std::min(ccdCount, 2u));
    for (unsigned ccd = 0u; ccd < loops; ++ccd) {
        const std::uint32_t ringPhys = representativePhysIdForCcd(cores, ccd);
        const OcmbResult rRes = mb.transactNvlCore(0u, ringPhys, 0x80000210u, 0u, true, mode, true);
        if (rRes.unboundedSpinWitnessed) st.addQuirk("Q11");
        if (rRes.error == 0 && ccd == 0u) {
            const int rVid = decodeOcmbVid((rRes.data >> 8) & 0xfffu);
            if (rVid > 0) state_.ringMv = rVid;
        }
    }

    st.opsLog.push_back("nvl_refresh_full_vcore=" + std::to_string(state_.vcoreMv));
    return st;
}

ActionStatus NvlXocController::stepPCoreRatio(R8LowLevelBus &bus, PlatformMemCfgSeam &memCfg,
                                              const std::vector<CoreDescriptor> &cores,
                                              int stepSign, unsigned ccdCount,
                                              ExecutionMode mode) {
    ActionStatus st;
    if (stepSign == 0) return st;
    const double stepRatio = granularStepMhz_ / 100.0;
    const double nextRatio = state_.pRatio + (stepSign > 0 ? stepRatio : -stepRatio);
    if (mode == ExecutionMode::SafeHardwareWrite && (nextRatio < 1.0 || nextRatio > 120.0)) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (genRc != 0) { st.error = genRc; return st; }
    const int ceilInt = static_cast<int>(std::ceil(nextRatio));
    const double minusMhz = std::max(0.0, (static_cast<double>(ceilInt) - nextRatio) * 100.0);
    const std::uint8_t rByte = static_cast<std::uint8_t>(ceilInt & 0xff);

    OcmbMailbox mb(bus);
    for (std::size_t i = 0; i < cores.size(); ++i) {
        if (!cores[i].isPCore) continue;
        const ActionStatus gs =
            setGranularFrequencyMinus(bus, cores[i].cpuIndex, true, cores[i].physId, minusMhz, mode);
        if (gs.error != 0) { st.error = gs.error; return st; }
        const OcmbResult getRes =
            mb.transactNvlCore(cores[i].cpuIndex, cores[i].physId, 0x80000010u, 0u, true, mode, true);
        if (getRes.error != 0) { st.error = getRes.error; return st; }
        const std::uint32_t base = (getRes.data == 0u) ? kCoreFallbackTemplate : getRes.data;
        const std::uint32_t nextEax = (base & 0xffffff00u) | rByte;
        const OcmbResult setRes =
            mb.transactNvlCore(cores[i].cpuIndex, cores[i].physId, 0x80000011u, nextEax, true, mode, true);
        if (setRes.error != 0) { st.error = setRes.error; return st; }
    }
    const int rc = bus.msrWrite(0u, kMsrTurboRatioLimit, fillEightBytes(rByte));
    if (rc != 0) { st.error = rc; return st; }
    const std::vector<std::uint8_t> trl(8u, rByte);
    for (unsigned ccd = 0u; ccd < ccdCount; ++ccd) {
        const int trc = memCfg.setOcTurboRatioLimits(false, ccd, trl);
        if (trc != 0) { st.error = trc; return st; }
    }
    state_.pRatio = nextRatio;
    st.opsLog.push_back("nvl_p_ratio=" + formatFixed(nextRatio, 2));
    return st;
}

ActionStatus NvlXocController::stepECoreRatio(R8LowLevelBus &bus, PlatformMemCfgSeam &memCfg,
                                              const std::vector<CoreDescriptor> &cores,
                                              int stepSign, unsigned ccdCount,
                                              ExecutionMode mode) {
    ActionStatus st;
    if (stepSign == 0) return st;
    const double stepRatio = granularStepMhz_ / 100.0;
    const double nextRatio = state_.eRatio + (stepSign > 0 ? stepRatio : -stepRatio);
    if (mode == ExecutionMode::SafeHardwareWrite && (nextRatio < 1.0 || nextRatio > 120.0)) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (genRc != 0) { st.error = genRc; return st; }
    const int ceilInt = static_cast<int>(std::ceil(nextRatio));
    const double minusMhz = std::max(0.0, (static_cast<double>(ceilInt) - nextRatio) * 100.0);
    const std::uint8_t rByte = static_cast<std::uint8_t>(ceilInt & 0xff);

    OcmbMailbox mb(bus);
    for (std::size_t i = 0; i < cores.size(); ++i) {
        if (cores[i].isPCore) continue;
        const ActionStatus gs =
            setGranularFrequencyMinus(bus, cores[i].cpuIndex, true, cores[i].physId, minusMhz, mode);
        if (gs.error != 0) { st.error = gs.error; return st; }
        const OcmbResult getRes =
            mb.transactNvlCore(cores[i].cpuIndex, cores[i].physId, 0x80000010u, 0u, true, mode, true);
        if (getRes.error != 0) { st.error = getRes.error; return st; }
        const std::uint32_t base = (getRes.data == 0u) ? kCoreFallbackTemplate : getRes.data;
        const std::uint32_t nextEax = (base & 0xffffff00u) | rByte;
        const OcmbResult setRes =
            mb.transactNvlCore(cores[i].cpuIndex, cores[i].physId, 0x80000011u, nextEax, true, mode, true);
        if (setRes.error != 0) { st.error = setRes.error; return st; }
    }
    const int rc = bus.msrWrite(0u, kMsrAtomTurboLimit, fillEightBytes(rByte));
    if (rc != 0) { st.error = rc; return st; }
    const std::vector<std::uint8_t> trl(8u, rByte);
    for (unsigned ccd = 0u; ccd < ccdCount; ++ccd) {
        const int trc = memCfg.setOcTurboRatioLimits(true, ccd, trl);
        if (trc != 0) { st.error = trc; return st; }
    }
    state_.eRatio = nextRatio;
    st.opsLog.push_back("nvl_e_ratio=" + formatFixed(nextRatio, 2));
    return st;
}

ActionStatus NvlXocController::stepRingRatio(R8LowLevelBus &bus, PlatformMemCfgSeam &memCfg,
                                             int delta, unsigned ccdCount, ExecutionMode mode,
                                             const std::vector<CoreDescriptor> *cores) {
    ActionStatus st;
    const int nextRatio = state_.ringRatio + delta;
    if (mode == ExecutionMode::SafeHardwareWrite && (nextRatio < 1 || nextRatio > 120)) {
        st.error = -ERANGE;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (genRc != 0) { st.error = genRc; return st; }
    OcmbMailbox mb(bus);
    const unsigned loops = std::max(1u, std::min(ccdCount, 2u));
    const std::uint8_t rByte = static_cast<std::uint8_t>(nextRatio & 0xff);
    for (unsigned ccd = 0u; ccd < loops; ++ccd) {
        std::uint32_t ringPhysId = ccd;
        if (cores && !cores->empty()) {
            ringPhysId = representativePhysIdForCcd(*cores, ccd);
        } else {
            std::uint32_t seamPhys = 0u;
            if (memCfg.ccdRepresentativePhysId(ccd, seamPhys)) {
                ringPhysId = seamPhys;
            }
        }
        const OcmbResult getRes =
            mb.transactNvlCore(0u, ringPhysId, 0x80000210u, 0u, true, mode, true);
        if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
        if (getRes.error != 0) { st.error = getRes.error; return st; }
        const std::uint32_t base = (getRes.data == 0u) ? kRingFallbackTemplate : getRes.data;
        const std::uint32_t eax = (base & 0xffffff00u) | static_cast<std::uint32_t>(rByte);
        const OcmbResult setRes =
            mb.transactNvlCore(0u, ringPhysId, 0x80000211u, eax, true, mode, true);
        if (setRes.unboundedSpinWitnessed) st.addQuirk("Q11");
        if (setRes.error != 0) { st.error = setRes.error; return st; }
        if (mode == ExecutionMode::SafeHardwareWrite && setRes.statusByte != 0u) {
            st.error = -EIO;
            return st;
        }
        const int rc = memCfg.setUfsMinMaxRatio(ccd, rByte, rByte);
        if (rc != 0) { st.error = rc; return st; }
    }
    state_.ringRatio = nextRatio;
    // R8 Diff 3 & 4: PB5/PB6 update ui->label_14 ([ui+0xe8]) with QString::number(new_ring_ratio).
    label14Text_ = std::to_string(nextRatio);
    st.opsLog.push_back("nvl_ring_label_14=" + label14Text_);
    return st;
}

ActionStatus NvlXocController::applyVoltages(R8LowLevelBus &bus, R8VrmController &vrmParent,
                                             R8SmbusI2cTransport &ecSmbus,
                                             const std::vector<CoreDescriptor> &cores,
                                             const NvlXocVoltageInputs &in,
                                             unsigned ccdCount, ExecutionMode mode) {
    ActionStatus st;
    lastStepdownRetries_ = 0;
    const int genRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (genRc != 0) { st.error = genRc; return st; }
    OcmbMailbox mb(bus);

    // 1. VCore clamped <= 2400 mV (0x960) via unified VRM_PARENT (no vrm2971).
    if (!trimWhitespace(in.vcoreIn).empty()) {
        int mv = 0;
        if (mode == ExecutionMode::SafeHardwareWrite) {
            if (!parseStrictInt(in.vcoreIn, mv) || mv < 0) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            mv = parseReplayInt(in.vcoreIn);
        }
        const int clamped = std::min(mv, kMaxVcoreMv);
        const R8VrmTransferResult wr =
            vrmParent.writeWord(kVrmRegVcoreMv, static_cast<std::uint16_t>(clamped));
        if (wr.error != 0) { st.error = wr.error; return st; }
        state_.vcoreMv = clamped;
        st.opsLog.push_back("nvl_vcore=" + std::to_string(clamped));
    }

    // Helper implementing R8 PB9/PB7 per-core & ring OCMB write with:
    // - rd_fused_pcratio(core) + 1 fallback when current ratio byte == 0
    // - bit 20 override forced ONLY on cores (Ring preserves bit 20 via & 0xfff00000u)
    // - automatic -10 raw 12-bit VID stepdown retry on status 0x12/0x04 (and 0x01 on Ring), Q11-bounded
    const auto writeWithStepdown = [&](unsigned cpu, std::uint32_t physId,
                                       std::uint32_t getCmd, std::uint32_t setCmd,
                                       int startMv, std::uint8_t zeroFallbackRatio,
                                       bool forceOverrideBit,
                                       const char *tag) -> int {
        const OcmbResult getRes =
            mb.transactNvlCore(cpu, physId, getCmd, 0u, true, mode, true);
        if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
        if (getRes.error != 0) return getRes.error;

        std::uint32_t ratioByte = getRes.data & 0xffu;
        if (ratioByte == 0u) {
            ratioByte = static_cast<std::uint32_t>(zeroFallbackRatio);
        }

        std::uint32_t curVid = encodeOcmbVid(startMv) & 0xfffu;
        const std::uint32_t upperMask = forceOverrideBit ? 0xffe00000u : 0xfff00000u;
        const std::uint32_t ovBit = forceOverrideBit ? kOverrideModeBit : 0u;
        for (unsigned attempt = 0; attempt < 64u; ++attempt) {
            const std::uint32_t eax =
                (getRes.data & upperMask) | ratioByte | ((curVid & 0xfffu) << 8) | ovBit;
            const OcmbResult setRes =
                mb.transactNvlCore(cpu, physId, setCmd, eax, true, mode, true);
            if (setRes.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (setRes.error != 0) return setRes.error;
            const bool retryStatus =
                (setRes.statusByte == kOcmbStepdownStatus) ||
                (setRes.statusByte == 0x04u) ||
                (!forceOverrideBit && setRes.statusByte == 0x01u);
            if (retryStatus) {
                ++lastStepdownRetries_;
                st.opsLog.push_back(std::string(tag) + "_status_retry_vid=" +
                                    std::to_string(curVid));
                if (curVid <= static_cast<std::uint32_t>(kOcmbStepdownDeltaMv)) return -EIO;
                curVid -= static_cast<std::uint32_t>(kOcmbStepdownDeltaMv);
                continue;
            }
            if (mode == ExecutionMode::SafeHardwareWrite && setRes.statusByte != 0u) {
                return -EIO;
            }
            st.opsLog.push_back(std::string(tag) + "_applied_mv=" +
                                std::to_string(decodeOcmbVid(curVid)) +
                                "_ratio=" + std::to_string(ratioByte));
            return 0;
        }
        return -EIO;
    };

    // 2. P-cores
    if (!trimWhitespace(in.pcoreV).empty()) {
        int pMv = 0;
        if (mode == ExecutionMode::SafeHardwareWrite) {
            if (!parseStrictInt(in.pcoreV, pMv) || pMv < 0 || pMv > 3000) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            pMv = parseReplayInt(in.pcoreV);
        }
        for (std::size_t i = 0; i < cores.size(); ++i) {
            if (!cores[i].isPCore) continue;
            const std::uint8_t fb = static_cast<std::uint8_t>(
                std::min<unsigned>(255u, static_cast<unsigned>(cores[i].fusedRatio) + 1u));
            const int rc = writeWithStepdown(cores[i].cpuIndex, cores[i].physId,
                                             0x80000010u, 0x80000011u, pMv, fb, true, "nvl_pcore");
            if (rc != 0) { st.error = rc; return st; }
        }
        state_.pcoreMv = pMv;
    }

    // 3. E-cores
    if (!trimWhitespace(in.ecoreV).empty()) {
        int eMv = 0;
        if (mode == ExecutionMode::SafeHardwareWrite) {
            if (!parseStrictInt(in.ecoreV, eMv) || eMv < 0 || eMv > 3000) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            eMv = parseReplayInt(in.ecoreV);
        }
        for (std::size_t i = 0; i < cores.size(); ++i) {
            if (cores[i].isPCore) continue;
            const std::uint8_t fb = static_cast<std::uint8_t>(
                std::min<unsigned>(255u, static_cast<unsigned>(cores[i].fusedRatio) + 1u));
            const int rc = writeWithStepdown(cores[i].cpuIndex, cores[i].physId,
                                             0x80000010u, 0x80000011u, eMv, fb, true, "nvl_ecore");
            if (rc != 0) { st.error = rc; return st; }
        }
        state_.ecoreMv = eMv;
    }

    // 4. EC-SMBus 0x22:1 (1.8V_CPU)
    if (!trimWhitespace(in.v1p8Cpu).empty()) {
        int mv1p8 = 0;
        if (mode == ExecutionMode::SafeHardwareWrite) {
            if (!parseStrictInt(in.v1p8Cpu, mv1p8)) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            mv1p8 = parseReplayInt(in.v1p8Cpu);
        }
        std::uint8_t enc = 0u;
        const int erc = encodeEcSmbus1p8V(mv1p8, enc, mode);
        if (erc != 0) { st.error = erc; return st; }
        const int wrc = ecSmbus.writeByte(kEcSmbus1p8Addr, kEcSmbus1p8Cmd, enc);
        if (wrc != 0) { st.error = wrc; return st; }
        state_.ec1p8Mv = mv1p8;
        st.opsLog.push_back("nvl_ec_1p8=" + std::to_string(mv1p8));
    }

    // 5. Ring CCD0/CCD1 OCMB 0x80000210/0x80000211 tile-routed via (physId & 0x1fff) << 13,
    //    preserving bit 20 (& 0xfff00000u) with raw VID -10 retry on 0x12/0x04/0x01.
    if (!trimWhitespace(in.ringV).empty()) {
        int rMv = 0;
        if (mode == ExecutionMode::SafeHardwareWrite) {
            if (!parseStrictInt(in.ringV, rMv) || rMv < 0 || rMv > 3000) {
                st.error = -EINVAL;
                return st;
            }
        } else {
            rMv = parseReplayInt(in.ringV);
        }
        const unsigned loops = std::max(1u, std::min(ccdCount, 2u));
        const std::uint8_t fbRing = static_cast<std::uint8_t>(
            state_.ringRatio > 0 ? (state_.ringRatio & 0xff) : 32);
        for (unsigned ccd = 0u; ccd < loops; ++ccd) {
            const std::uint32_t ringPhysId = representativePhysIdForCcd(cores, ccd);
            const int rc = writeWithStepdown(0u, ringPhysId,
                                             0x80000210u, 0x80000211u,
                                             rMv, fbRing, false, "nvl_ring");
            if (rc != 0) { st.error = rc; return st; }
        }
        state_.ringMv = rMv;
    }

    return st;
}

ActionStatus NvlXocController::saveProfile(ProfileStore &store, const std::string &path) const {
    ActionStatus st;
    std::ostringstream oss;
    oss << state_.vcoreMv << '\n'
        << state_.pcoreMv << '\n'
        << state_.ecoreMv << '\n'
        << state_.ringMv << '\n'
        << state_.ec1p8Mv << '\n'
        << formatFixed(state_.pRatio, 2) << '\n'
        << formatFixed(state_.eRatio, 2) << '\n'
        << state_.ringRatio << '\n';
    const std::string text = oss.str();
    const std::vector<std::uint8_t> bytes(text.begin(), text.end());
    st.error = store.writeBytes(path, bytes);
    return st;
}

ActionStatus NvlXocController::loadProfile(ProfileStore &store, const std::string &path,
                                           R8LowLevelBus &bus, R8VrmController &vrmParent,
                                           R8SmbusI2cTransport &ecSmbus,
                                           PlatformMemCfgSeam &memCfg,
                                           const std::vector<CoreDescriptor> &cores,
                                           unsigned ccdCount, ExecutionMode mode) {
    ActionStatus st;
    const int genRc = r8RequireIntelGen(bus, kIntelGenNvl);
    if (genRc != 0) { st.error = genRc; return st; }
    std::vector<std::uint8_t> bytes;
    const int rc = store.readBytes(path, bytes);
    if (rc != 0) { st.error = rc; return st; }
    const std::vector<std::string> lines = splitLines(std::string(bytes.begin(), bytes.end()));
    if (lines.size() < 8u) { st.error = -EINVAL; return st; }

    NvlXocProfile next;
    // Raw ELF nvl_xoc::on_pushButton_7_clicked (0x691680): all 8 lines parsed via toDouble().
    if (!parseStrictDoubleAsInt(lines[0], next.vcoreMv) ||
        !parseStrictDoubleAsInt(lines[1], next.pcoreMv) ||
        !parseStrictDoubleAsInt(lines[2], next.ecoreMv) ||
        !parseStrictDoubleAsInt(lines[3], next.ringMv) ||
        !parseStrictDoubleAsInt(lines[4], next.ec1p8Mv) ||
        !parseStrictDouble(lines[5], next.pRatio) ||
        !parseStrictDouble(lines[6], next.eRatio) ||
        !parseStrictDoubleAsInt(lines[7], next.ringRatio)) {
        st.error = -EINVAL;
        return st;
    }

    if (mode == ExecutionMode::SafeHardwareWrite) {
        if (next.vcoreMv < 0 ||
            next.pcoreMv < 0 || next.pcoreMv > 3000 ||
            next.ecoreMv < 0 || next.ecoreMv > 3000 ||
            next.ringMv < 0 || next.ringMv > 3000) {
            st.error = -ERANGE;
            return st;
        }
        std::uint8_t encCheck = 0u;
        if (encodeEcSmbus1p8V(next.ec1p8Mv, encCheck, mode) != 0) {
            st.error = -ERANGE;
            return st;
        }
        if (next.pRatio < 0.0 || (next.pRatio > 0.0 && (next.pRatio < 1.0 || next.pRatio > 120.0)) ||
            next.eRatio < 0.0 || (next.eRatio > 0.0 && (next.eRatio < 1.0 || next.eRatio > 120.0)) ||
            next.ringRatio < 0 || next.ringRatio > 120) {
            st.error = -ERANGE;
            return st;
        }
    }

    state_.pRatio = next.pRatio;
    state_.eRatio = next.eRatio;
    state_.ringRatio = next.ringRatio;

    OcmbMailbox mb(bus);
    // Raw ELF PB7 (0x691680): enable per-core override (0x80000014/15 bit 3) before applying profile.
    const int ovRc = writePerCoreOverrideEnable(mb, mode, st);
    if (ovRc != 0) { st.error = ovRc; return st; }

    NvlXocVoltageInputs vin;
    vin.vcoreIn = std::to_string(next.vcoreMv);
    vin.pcoreV = std::to_string(next.pcoreMv);
    vin.ecoreV = std::to_string(next.ecoreMv);
    vin.ringV = std::to_string(next.ringMv);
    vin.v1p8Cpu = std::to_string(next.ec1p8Mv);

    const ActionStatus vst = applyVoltages(bus, vrmParent, ecSmbus, cores, vin, ccdCount, mode);
    st.opsLog.insert(st.opsLog.end(), vst.opsLog.begin(), vst.opsLog.end());
    for (std::size_t q = 0; q < vst.quirksTriggered.size(); ++q) {
        st.addQuirk(vst.quirksTriggered[q].c_str());
    }
    if (vst.error != 0) { st.error = vst.error; return st; }

    // Raw ELF PB7 (0x691680) applies loaded P-core & E-core ratios to hardware:
    // per-core set_granular_frequency_minus + wrratio (0x8000001c/1d) + OCMB 0x80000010/11
    // + MSR 0x1AD/0x650 + Set_OcTurboRatioLimits.
    const auto applyLoadedCoreRatio = [&](bool isECore, double targetRatio) -> int {
        if (targetRatio <= 0.0) return 0;
        const double clampedRatio = std::min(std::max(targetRatio, 1.0), 120.0);
        const int ceilInt = static_cast<int>(std::ceil(clampedRatio));
        const double minusMhz = std::max(0.0, (static_cast<double>(ceilInt) - clampedRatio) * 100.0);
        const std::uint8_t rByte = static_cast<std::uint8_t>(ceilInt & 0xff);
        for (std::size_t ci = 0; ci < cores.size(); ++ci) {
            if (isECore ? cores[ci].isPCore : !cores[ci].isPCore) continue;
            const ActionStatus gs =
                setGranularFrequencyMinus(bus, cores[ci].cpuIndex, true, cores[ci].physId, minusMhz, mode);
            for (std::size_t q = 0; q < gs.quirksTriggered.size(); ++q) {
                st.addQuirk(gs.quirksTriggered[q].c_str());
            }
            if (gs.error != 0) return gs.error;

            // wrratio (OCMB 0x8000001c -> 0x8000001d tile-routed)
            const OcmbResult g1c =
                mb.transactNvlCore(cores[ci].cpuIndex, cores[ci].physId, 0x8000001cu, 0u, true, mode, true);
            if (g1c.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (g1c.error != 0) return g1c.error;
            const OcmbResult s1d =
                mb.transactNvlCore(cores[ci].cpuIndex, cores[ci].physId, 0x8000001du,
                                   (g1c.data & 0xffffff00u) | static_cast<std::uint32_t>(rByte),
                                   true, mode, true);
            if (s1d.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (s1d.error != 0) return s1d.error;
            if (mode == ExecutionMode::SafeHardwareWrite && s1d.statusByte != 0u) return -EIO;

            const OcmbResult getRes =
                mb.transactNvlCore(cores[ci].cpuIndex, cores[ci].physId, 0x80000010u, 0u, true, mode, true);
            if (getRes.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (getRes.error != 0) return getRes.error;
            const std::uint32_t base = (getRes.data == 0u) ? kCoreFallbackTemplate : getRes.data;
            const std::uint32_t nextEax = (base & 0xffffff00u) | static_cast<std::uint32_t>(rByte);
            const OcmbResult setRes =
                mb.transactNvlCore(cores[ci].cpuIndex, cores[ci].physId, 0x80000011u, nextEax, true, mode, true);
            if (setRes.unboundedSpinWitnessed) st.addQuirk("Q11");
            if (setRes.error != 0) return setRes.error;
            if (mode == ExecutionMode::SafeHardwareWrite && setRes.statusByte != 0u) return -EIO;
        }
        const int mrc = bus.msrWrite(0u, isECore ? kMsrAtomTurboLimit : kMsrTurboRatioLimit,
                                     fillEightBytes(rByte));
        if (mrc != 0) return mrc;
        const std::vector<std::uint8_t> trl(8u, rByte);
        for (unsigned ccd = 0u; ccd < ccdCount; ++ccd) {
            const int trc = memCfg.setOcTurboRatioLimits(isECore, ccd, trl);
            if (trc != 0) return trc;
        }
        st.opsLog.push_back(std::string(isECore ? "nvl_load_e_ratio=" : "nvl_load_p_ratio=") +
                            formatFixed(clampedRatio, 2));
        return 0;
    };

    if (next.pRatio > 0.0) {
        const int prc = applyLoadedCoreRatio(false, next.pRatio);
        if (prc != 0) { st.error = prc; return st; }
    }
    if (next.eRatio > 0.0) {
        const int erc = applyLoadedCoreRatio(true, next.eRatio);
        if (erc != 0) { st.error = erc; return st; }
    }

    if (next.ringRatio > 0) {
        const ActionStatus ringSt = stepRingRatio(bus, memCfg, 0, ccdCount, mode, &cores);
        st.opsLog.insert(st.opsLog.end(), ringSt.opsLog.begin(), ringSt.opsLog.end());
        for (std::size_t q = 0; q < ringSt.quirksTriggered.size(); ++q) {
            st.addQuirk(ringSt.quirksTriggered[q].c_str());
        }
        if (ringSt.error != 0) {
            st.error = ringSt.error;
            return st;
        }
    }
    return st;
}

// ============================================================================
// 2. Group E -- Intel Monitoring & Workers
// ============================================================================

// --- 2.1 intel_pm0 ---

ActionStatus IntelPm0Monitor::init(R8LowLevelBus &bus, bool isArl,
                                   IntelPm0StaticSnapshot &snapshotOut) {
    ActionStatus st;
    snapshot_ = IntelPm0StaticSnapshot();
    snapshot_.isArl = isArl;
    prevEnergyRaw_ = 0;
    hasPrevEnergy_ = false;
    prevTimestampUs_ = 0;
    hasPrevTimestamp_ = false;
    timerActive_ = false;
    snapshotOut = snapshot_;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        st.error = vendorRc;
        return st;
    }

    std::uint64_t val = 0;
    if (bus.msrRead(0u, kMsrUcodeRev, val) == 0) {
        snapshot_.ucodeRev = static_cast<std::uint32_t>(val >> 32);
    }
    if (bus.msrRead(0u, kMsrTurboRatioLimit, val) == 0) {
        snapshot_.fused1ad = val;
    }
    if (bus.msrRead(0u, kMsrAtomTurboLimit, val) == 0) {
        snapshot_.fused650 = val;
    }
    std::uint64_t raw606 = 0ULL;
    if (bus.msrRead(0u, kMsrRaplPowerUnit, raw606) == 0 && raw606 != 0ULL) {
        const std::uint8_t esu = static_cast<std::uint8_t>((raw606 >> 8) & 0x1fu);
        if (esu != 0u) {
            snapshot_.raplEnergyStatusUnits = esu;
            snapshot_.raplEnergyUnitJoules = std::ldexp(1.0, -static_cast<int>(esu));
            snapshot_.hasRaplEnergyUnit = true;
        }
    }
    if (bus.msrRead(0u, kMsrPkgEnergyStatus, val) == 0) {
        snapshot_.initialEnergyRaw = val & 0xffffffffULL;
        prevEnergyRaw_ = snapshot_.initialEnergyRaw;
        hasPrevEnergy_ = true;
        prevTimestampUs_ = bus.clock().nowUs();
        hasPrevTimestamp_ = true;
    }
    timerActive_ = true;
    snapshotOut = snapshot_;
    return st;
}

IntelPm0TickOutput IntelPm0Monitor::tick(R8LowLevelBus &bus,
                                         const std::vector<CoreDescriptor> &cores,
                                         double rawBclkMhz, int tccTempC,
                                         double energyUnitJoules,
                                         int currentScrollV, int currentScrollH,
                                         ExecutionMode mode) {
    IntelPm0TickOutput out;
    out.effectiveBclkMhz =
        (rawBclkMhz <= 0.0 || rawBclkMhz > 1000.0 || !std::isfinite(rawBclkMhz)) ? 100.0 : rawBclkMhz;
    out.preservedScrollV = currentScrollV;
    out.preservedScrollH = currentScrollH;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        out.error = vendorRc;
        return out;
    }

    const double effUnit =
        (energyUnitJoules > 0.0 && std::isfinite(energyUnitJoules))
            ? energyUnitJoules
            : (snapshot_.hasRaplEnergyUnit ? snapshot_.raplEnergyUnitJoules
                                           : (1.0 / 16384.0));
    out.energyUnitUsedJoules = effUnit;

    std::uint64_t curEnergy = 0;
    if (bus.msrRead(0u, kMsrPkgEnergyStatus, curEnergy) == 0) {
        const std::uint64_t nowUs = bus.clock().nowUs();
        const std::uint32_t raw32 = static_cast<std::uint32_t>(curEnergy & 0xffffffffULL);
        if (hasPrevEnergy_) {
            const double dtSec = (hasPrevTimestamp_ && nowUs > prevTimestampUs_)
                ? (static_cast<double>(nowUs - prevTimestampUs_) / 1e6)
                : 1.0;
            const std::uint32_t delta = raw32 - static_cast<std::uint32_t>(prevEnergyRaw_);
            out.measuredDtSec = dtSec;
            out.energyDeltaRaw = delta;
            out.packagePowerW = (static_cast<double>(delta) * effUnit) / dtSec;
        }
        prevEnergyRaw_ = raw32;
        hasPrevEnergy_ = true;
        prevTimestampUs_ = nowUs;
        hasPrevTimestamp_ = true;
    }

    std::ostringstream oss;
    oss << "Core\tFreq MHz\tDTS C\tVID mv\tPC\tEff Fr\n";

    for (std::size_t i = 0; i < cores.size(); ++i) {
        CoreMonitorSample s;
        s.cpuIndex = cores[i].cpuIndex;
        double ratio = 0.0;
        int vidMv = 0;
        int rc = readMsr198RatioAndVid(bus, cores[i].cpuIndex, ratio, vidMv);
        if (rc != 0) {
            out.error = rc;
            return out;
        }
        if (snapshot_.isArl) {
            double granMinus = 0.0;
            if (readGranularFrequencyMinus(bus, cores[i].cpuIndex, false, 0u, granMinus, mode) == 0) {
                ratio -= granMinus / 100.0;
            }
        }
        int tempC = 0;
        std::uint32_t thermLog = 0;
        rc = readMsr19cDtsTemp(bus, cores[i].cpuIndex, tccTempC, tempC, thermLog);
        if (rc != 0) {
            out.error = rc;
            return out;
        }
        out.clipping.thermStatusLog |= thermLog;
        s.ratio = ratio;
        s.freqMhz = static_cast<int>(ratio * out.effectiveBclkMhz);
        s.vidMv = vidMv;
        s.dtsTempC = tempC;
        s.effFreqMhz = ratio * out.effectiveBclkMhz;
        out.cores.push_back(s);

        oss << "Core" << s.cpuIndex << '\t'
            << s.freqMhz << '\t'
            << s.dtsTempC << '\t'
            << s.vidMv << '\t'
            << static_cast<int>(cores[i].fusedRatio) << '\t'
            << static_cast<int>(s.effFreqMhz) << '\n';
    }

    if (!cores.empty()) {
        readClippingLogs(bus, cores[0].cpuIndex, out.clipping);
    }
    oss << "Pkg Power: " << formatFixed(out.packagePowerW, 2) << " W\n";
    out.formattedTable = oss.str();
    return out;
}

// --- 2.2 intel_pm2 + workers ---

Pm1DoneEvent IntelPm2Worker::runOnce(PlatformMemCfgSeam &memCfg) {
    Pm1DoneEvent ev;
    ev.error = memCfg.readPm1Telemetry(ev.telemetryValues);
    return ev;
}

PmCoreSampleBatch IntelPm2Worker2::runOnce(R8LowLevelBus &bus,
                                           const std::vector<CoreDescriptor> &cores,
                                           double bclkMhz, int tccTempC) {
    PmCoreSampleBatch batch;
    batch.tccTempC = tccTempC;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        batch.error = vendorRc;
        return batch;
    }
    const double effBclk =
        (bclkMhz <= 0.0 || bclkMhz > 1000.0 || !std::isfinite(bclkMhz)) ? 100.0 : bclkMhz;

    for (std::size_t i = 0; i < cores.size(); ++i) {
        CoreMonitorSample s;
        s.cpuIndex = cores[i].cpuIndex;
        double ratio = 0.0;
        int vidMv = 0;
        int rc = readMsr198RatioAndVid(bus, cores[i].cpuIndex, ratio, vidMv);
        if (rc != 0) { batch.error = rc; return batch; }
        int tempC = 0;
        std::uint32_t thermLog = 0;
        rc = readMsr19cDtsTemp(bus, cores[i].cpuIndex, tccTempC, tempC, thermLog);
        if (rc != 0) { batch.error = rc; return batch; }
        batch.clipping.thermStatusLog |= thermLog;

        s.ratio = ratio;
        s.freqMhz = static_cast<int>(ratio * effBclk);
        s.vidMv = vidMv;
        s.dtsTempC = tempC;
        s.effFreqMhz = ratio * effBclk;
        batch.cores.push_back(s);
    }
    if (!cores.empty()) {
        readClippingLogs(bus, cores[0].cpuIndex, batch.clipping);
    }
    return batch;
}

Pm2DoneResult IntelPm2Monitor::onPm2Done(R8LowLevelBus &bus,
                                         const std::vector<CoreDescriptor> &cores,
                                         const Pm1DoneEvent &ev,
                                         ExecutionMode mode,
                                         unsigned maxOcmbPolls) {
    Pm2DoneResult res;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        res.status.error = vendorRc;
        return res;
    }
    if (ev.error != 0) {
        res.status.error = ev.error;
        return res;
    }
    telemetryLabels_ = ev.telemetryValues;
    res.telemetryLabels = telemetryLabels_;

    // Q11: Original intel_pm2::pm2_done had an UNBOUNDED OCMB 0x8000001c spin per core.
    // SafeHardwareWrite enforces finite maxOcmbPolls (default 200 -> -ETIMEDOUT).
    OcmbMailbox mb(bus, maxOcmbPolls);
    for (std::size_t i = 0; i < cores.size(); ++i) {
        const OcmbResult r =
            mb.transact(cores[i].cpuIndex, 0x8000001cu, 0u, true, false, mode, true);
        if (r.unboundedSpinWitnessed) res.status.addQuirk("Q11");
        if (r.error != 0) {
            res.status.error = r.error;
            return res;
        }
        res.ocmb1cValues.push_back(r.data);
    }
    res.workerRestarted = !stopRequested_;
    return res;
}

void IntelPm2Monitor::onPm3Done(const PmCoreSampleBatch &batch) {
    if (batch.error == 0) {
        lastCores_ = batch.cores;
        ++restretchCount_;
    }
}

// --- 2.3 intel_pm3 + workers (R8 CHANGED) ---

Pm1DoneEvent IntelPm3Worker::runOnce(PlatformMemCfgSeam &memCfg) {
    Pm1DoneEvent ev;
    ev.error = memCfg.readPm1Telemetry(ev.telemetryValues);
    return ev;
}

PmCoreSampleBatch IntelPm3Worker2::runOnce(R8LowLevelBus &bus,
                                           const std::vector<CoreDescriptor> &cores,
                                           double liveBclkMhz, int tccTempC,
                                           PlatformMemCfgSeam *adcSeam,
                                           bool useAdc, ExecutionMode mode,
                                           unsigned maxOcmbPolls) {
    PmCoreSampleBatch batch;
    batch.tccTempC = tccTempC;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        batch.error = vendorRc;
        return batch;
    }
    const double effLiveBclk = (liveBclkMhz == 0.0 || !std::isfinite(liveBclkMhz)) ? 100.0 : liveBclkMhz;

    std::vector<double> adcVftMv;
    if (useAdc && adcSeam) {
        const int arc = adcSeam->readNvlAdcVftMv(adcVftMv);
        if (arc != 0) {
            batch.error = arc;
            return batch;
        }
    }

    for (std::size_t i = 0; i < cores.size(); ++i) {
        const CoreDescriptor &core = cores[i];
        CoreMonitorSample s;
        s.cpuIndex = core.cpuIndex;

        // R8 CHANGED: Try MSR 0x196 (Rd_Core_Pll_Ratio_Voltage_New) first;
        // if freq == 0.0, fall back to legacy MSR 0x198 - granular_minus / 100.0.
        double freq196 = 0.0;
        int vid196 = 0;
        double ratio = 0.0;
        int vidMv = 0;
        const int rc196 = rdCorePllRatioVoltageNew(bus, core.cpuIndex, freq196, vid196);
        if (rc196 == 0 && freq196 != 0.0) {
            ratio = freq196 / 100.0;
            vidMv = vid196;
            s.usedMsr196 = true;
        } else {
            const int rc198 = readMsr198RatioAndVid(bus, core.cpuIndex, ratio, vidMv);
            if (rc198 != 0) {
                batch.error = rc198;
                return batch;
            }
            double granMinus = 0.0;
            if (readGranularFrequencyMinus(bus, core.cpuIndex, true, core.physId,
                                           granMinus, mode, maxOcmbPolls) == 0) {
                ratio -= granMinus / 100.0;
            }
            s.usedMsr196 = false;
        }

        if (useAdc && i < adcVftMv.size()) {
            const double clampedAdc = std::isfinite(adcVftMv[i])
                ? std::min(std::max(adcVftMv[i], 0.0), 10000.0)
                : 0.0;
            vidMv = static_cast<int>(std::llround(clampedAdc));
        }

        const double safeLiveBclk =
            (effLiveBclk > 0.0 && effLiveBclk <= 1000.0) ? effLiveBclk : 100.0;
        const double mulBclk = core.useLiveBclk ? safeLiveBclk : 100.0;
        int tempC = 0;
        std::uint32_t thermLog = 0;
        const int trc = readMsr19cDtsTemp(bus, core.cpuIndex, tccTempC, tempC, thermLog);
        if (trc != 0) {
            batch.error = trc;
            return batch;
        }
        batch.clipping.thermStatusLog |= thermLog;

        s.ratio = ratio;
        const double clampedFreq = std::min(std::max(ratio * mulBclk, 0.0), 1000000.0);
        s.freqMhz = static_cast<int>(std::llround(clampedFreq));
        s.vidMv = vidMv;
        s.dtsTempC = tempC;
        s.effFreqMhz = ratio * mulBclk;
        batch.cores.push_back(s);
    }

    if (!cores.empty()) {
        readClippingLogs(bus, cores[0].cpuIndex, batch.clipping);
    }
    return batch;
}

Pm3InitResult IntelPm3Monitor::init(R8LowLevelBus &bus,
                                    const std::vector<CoreDescriptor> &cores,
                                    const PlatformEnv &env, bool userChoseAdc) {
    Pm3InitResult res;
    pllFastPathFlag_ = 0u;
    useAdcReader_ = false;
    stopRequested_ = false;
    tickCount_ = 0u;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        res.status.error = vendorRc;
        return res;
    }

    // R8 NEW: Probe Rd_Core_Pll_Ratio_Voltage_New (MSR 0x196) on core 0.
    if (!cores.empty()) {
        double freq = 0.0;
        int vid = 0;
        if (rdCorePllRatioVoltageNew(bus, cores[0].cpuIndex, freq, vid) == 0 && freq != 0.0) {
            pllFastPathFlag_ = 0x0101u;
        }
    }
    res.pllFastPathFlag = pllFastPathFlag_;

    // VZEDC board ADC prompt -> NVL_ADC_READER2
    if (env.motherboardName().find("VZEDC") != std::string::npos) {
        res.adcPromptShown = true;
        res.status.dialogShown = true;
        res.status.dialogTitle = "Question";
        res.status.dialogBody = "Voltage by VID or by ADC (Slower) ?";
        if (userChoseAdc) {
            useAdcReader_ = true;
            res.usingAdcReader = true;
        }
    }
    return res;
}

Pm3DoneResult IntelPm3Monitor::onPm2Done(R8LowLevelBus &bus,
                                         const std::vector<CoreDescriptor> &cores,
                                         const Pm1DoneEvent &ev,
                                         PlatformMemCfgSeam *adcSeam,
                                         unsigned ccdCount,
                                         ExecutionMode mode) {
    Pm3DoneResult res;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        res.status.error = vendorRc;
        return res;
    }
    if (ev.error != 0) {
        res.status.error = ev.error;
        return res;
    }

    res.telemetryLabels = ev.telemetryValues;
    if (useAdcReader_ && adcSeam) {
        if (ccdCount >= 2u) {
            if (res.telemetryLabels.size() <= kAdcDualCcdIdx1) {
                res.telemetryLabels.resize(kAdcDualCcdIdx1 + 1u, 0.0);
            }
            double mv0 = 0.0;
            double mv1 = 0.0;
            int rc = adcSeam->readNvlAdcRailMv(0u, mv0);
            if (rc != 0) { res.status.error = rc; return res; }
            rc = adcSeam->readNvlAdcRailMv(1u, mv1);
            if (rc != 0) { res.status.error = rc; return res; }
            res.telemetryLabels[kAdcDualCcdIdx0] = mv0;
            res.telemetryLabels[kAdcDualCcdIdx1] = mv1;
        } else {
            if (res.telemetryLabels.size() <= kAdcSingleCcdIdx) {
                res.telemetryLabels.resize(kAdcSingleCcdIdx + 1u, 0.0);
            }
            double mv0 = 0.0;
            const int rc = adcSeam->readNvlAdcRailMv(0u, mv0);
            if (rc != 0) { res.status.error = rc; return res; }
            res.telemetryLabels[kAdcSingleCcdIdx] = mv0;
        }
    }

    res.tickIndex = tickCount_;
    // Every 15 ticks (tick % 15 == 0): poll OCMB 0x8000001c per core with 200-iter (0xc8) bound!
    if ((tickCount_ % kOcmb1cTickModulus) == 0u) {
        res.polledOcmb1cThisTick = true;
        OcmbMailbox mb(bus, kOcmb1cMaxPolls);
        for (std::size_t i = 0; i < cores.size(); ++i) {
            const OcmbResult r =
                mb.transactNvlCore(cores[i].cpuIndex, cores[i].physId, 0x8000001cu, 0u,
                                   true, mode, false);
            if (r.error != 0) {
                res.status.error = r.error;
                ++tickCount_;
                return res;
            }
            res.ocmb1cValues.push_back(r.data);
        }
    }
    ++tickCount_;
    res.workerRestarted = !stopRequested_;
    return res;
}

void IntelPm3Monitor::onPm3Done(const PmCoreSampleBatch &batch) {
    if (batch.error == 0) {
        lastCores_ = batch.cores;
    }
}

// ============================================================================
// 3. Group F -- Perf Bias, HGS, Perf Metrics, HEDT & Tier-2 Tools
// ============================================================================

// --- 3.1 intel_perfbias ---

int IntelPerfBiasTool::isEnabled(R8LowLevelBus &bus, unsigned cpu, bool &enabledOut) {
    enabledOut = false;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) return vendorRc;
    std::uint64_t val = 0;
    const int rc = bus.msrRead(cpu, kMsrSpecCtrl, val);
    if (rc != 0) return rc;
    enabledOut = ((val >> 1) & 1ULL) != 0ULL;
    return 0;
}

ActionStatus IntelPerfBiasTool::apply(R8LowLevelBus &bus, const std::vector<unsigned> &cpus,
                                      bool enable) {
    ActionStatus st;
    if (cpus.empty()) {
        st.error = -EINVAL;
        return st;
    }
    // P0 CROSS-VENDOR HAZARD GUARD: Intel PerfBias writes MSR 0x48 (IA32_SPEC_CTRL),
    // which ALSO exists on AMD Zen 5 and would silently corrupt Spectre mitigations!
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        st.error = vendorRc;
        return st;
    }
    std::uint64_t cur = 0;
    int rc = bus.msrRead(cpus[0], kMsrSpecCtrl, cur);
    if (rc != 0) { st.error = rc; return st; }

    if (enable) cur |= 2ULL;
    else cur &= ~2ULL;

    for (std::size_t i = 0; i < cpus.size(); ++i) {
        rc = bus.msrWrite(cpus[i], kMsrSpecCtrl, cur);
        if (rc != 0) { st.error = rc; return st; }
        rc = bus.clock().delayUs(kPerCoreDelayUs);
        if (rc != 0) { st.error = rc; return st; }
    }
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

// --- 3.2 arl_perf_bias ---

const char *ArlPerfBiasTool::presetLabel(ArlPerfBiasPreset preset) {
    switch (preset) {
    case ArlPerfBiasPreset::GbBias:        return "GB bias";
    case ArlPerfBiasPreset::R23CbBias:     return "R23 CB bias";
    case ArlPerfBiasPreset::ThreeDMark:    return "3D Mark";
    case ArlPerfBiasPreset::YCruncher1B:   return "YCruncher 1B";
    case ArlPerfBiasPreset::YCruncher2_5B: return "YCruncher 2.5B";
    case ArlPerfBiasPreset::R24CbBias:     return "R24 CB bias";
    case ArlPerfBiasPreset::SevenZip:      return "7Zip";
    case ArlPerfBiasPreset::Default:       return "Default";
    }
    return "Default";
}

ActionStatus ArlPerfBiasTool::apply(R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
                                    ArlPerfBiasPreset preset) {
    ActionStatus st;
    if (cores.empty()) {
        st.error = -EINVAL;
        return st;
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        st.error = vendorRc;
        return st;
    }

    bool hasECores = false;
    for (std::size_t i = 0; i < cores.size(); ++i) {
        if (!cores[i].isPCore) {
            hasECores = true;
            break;
        }
    }

    const auto writeAll = [&](std::uint32_t msr, std::uint64_t val) -> int {
        for (std::size_t i = 0; i < cores.size(); ++i) {
            const int rc = bus.msrWrite(cores[i].cpuIndex, msr, val);
            if (rc != 0) return rc;
        }
        return 0;
    };
    const auto writeECores = [&](std::uint32_t msr, std::uint64_t val) -> int {
        for (std::size_t i = 0; i < cores.size(); ++i) {
            if (cores[i].isPCore) continue;
            const int rc = bus.msrWrite(cores[i].cpuIndex, msr, val);
            if (rc != 0) return rc;
        }
        return 0;
    };
    const auto writePCoresOrAllIfNoE = [&](std::uint32_t msr, std::uint64_t val) -> int {
        for (std::size_t i = 0; i < cores.size(); ++i) {
            if (hasECores && !cores[i].isPCore) continue;
            const int rc = bus.msrWrite(cores[i].cpuIndex, msr, val);
            if (rc != 0) return rc;
        }
        return 0;
    };
    const auto writeECoreTuner8 = [&](std::uint64_t t0, std::uint64_t t1, std::uint64_t t2,
                                      std::uint64_t t3, std::uint64_t t4, std::uint64_t t5,
                                      std::uint64_t t6, std::uint64_t t7) -> int {
        const std::uint64_t vals[8] = {t0, t1, t2, t3, t4, t5, t6, t7};
        for (unsigned k = 0u; k < 8u; ++k) {
            const int rc = writeECores(kMsrAtomLlcTunerBase + k, vals[k]);
            if (rc != 0) return rc;
        }
        return 0;
    };
    const auto writeECoreTuner4 = [&](std::uint64_t t0, std::uint64_t t1,
                                      std::uint64_t t2, std::uint64_t t3) -> int {
        const std::uint64_t vals[4] = {t0, t1, t2, t3};
        for (unsigned k = 0u; k < 4u; ++k) {
            const int rc = writeECores(kMsrAtomLlcTunerBase + k, vals[k]);
            if (rc != 0) return rc;
        }
        return 0;
    };

    int rc = 0;
    switch (preset) {
    case ArlPerfBiasPreset::GbBias:
        // Pre-call: set_gb_bias_arl (0x392b70)
        rc = writeAll(kMsrSpecCtrl, 1ULL);
        if (rc == 0) rc = writePCoresOrAllIfNoE(kMsrPrefetchCtrl, 0x100ULL);
        if (rc == 0 && hasECores) {
            rc = writeECores(kMsrPrefetchCtrl, 0ULL);
            if (rc == 0) {
                rc = writeECoreTuner8(0x11e007e041000170ULL, 0x0000250122000001ULL,
                                      0x2800e2860ccffdd0ULL, 0x0001f9cc00000000ULL,
                                      0x05fffffffffffd98ULL, 0ULL, 0ULL, 0ULL);
            }
        }
        // Inline override for GB bias
        if (rc == 0) rc = writeAll(kMsrPrefetchCtrl, 0ULL);
        if (rc == 0) {
            rc = writeECoreTuner4(0x0000000000000004ULL, 0x0000000018a00000ULL,
                                  0x0000000000000000ULL, 0x0000000000000000ULL);
        }
        break;

    case ArlPerfBiasPreset::R23CbBias:
        // Pre-call: set_cb_bias_arl (0x392dd0), skips inline loop.
        rc = writeAll(kMsrSpecCtrl, 3ULL);
        if (rc == 0) rc = writePCoresOrAllIfNoE(kMsrPrefetchCtrl, 0x100ULL);
        if (rc == 0 && hasECores) rc = writeECores(kMsrPrefetchCtrl, 0ULL);
        break;

    case ArlPerfBiasPreset::ThreeDMark:
        rc = writeECores(kMsrPrefetchCtrl, 0x88ULL);
        if (rc == 0) {
            rc = writeECoreTuner4(0x248837ea470906d0ULL, 0x0000171121547800ULL,
                                  0x2800e2860cb2046cULL, 0x0001f9cc00000000ULL);
        }
        break;

    case ArlPerfBiasPreset::YCruncher1B:
        rc = writeECores(kMsrPrefetchCtrl, 0x80ULL);
        if (rc == 0) {
            rc = writeECoreTuner4(0x208831aa470906c3ULL, 0x0000171124d47800ULL,
                                  0x2800e2860cd0046cULL, 0x0001f9cc00000000ULL);
        }
        break;

    case ArlPerfBiasPreset::YCruncher2_5B:
        rc = writeECores(kMsrPrefetchCtrl, 0x80ULL);
        if (rc == 0) {
            rc = writeECoreTuner4(0x0088374a470906c5ULL, 0x0000171122147800ULL,
                                  0x2800e2860cd0046cULL, 0x0001f9cc00000000ULL);
        }
        break;

    case ArlPerfBiasPreset::R24CbBias:
        rc = writeAll(kMsrPrefetchCtrl, 1ULL);
        if (rc == 0) {
            rc = writeECoreTuner4(0x0800024000000008ULL, 0x000000001dc00000ULL,
                                  0x00000000006c4000ULL, 0x0000014000000000ULL);
        }
        break;

    case ArlPerfBiasPreset::SevenZip:
        rc = writeAll(kMsrPrefetchCtrl, 1ULL);
        if (rc == 0) {
            rc = writeECoreTuner4(0x1400064000000017ULL, 0x0000000000000000ULL,
                                  0x0000000000000000ULL, 0x0000000000000000ULL);
        }
        break;

    case ArlPerfBiasPreset::Default:
        // Pre-call: set_default_bias_arl (0x392ee0)
        rc = writeAll(kMsrSpecCtrl, 1ULL);
        if (rc == 0) rc = writeAll(kMsrPrefetchCtrl, 0ULL);
        if (rc == 0 && hasECores) {
            rc = writeECoreTuner8(0x100007e040ffed70ULL, 0x0000250122000001ULL,
                                  0x2800e2860ccffdd0ULL, 0x0001f9cc00000000ULL,
                                  0x05fffffffffffd98ULL, 0ULL, 0ULL, 0ULL);
        }
        // Inline E-core writes for Default
        if (rc == 0) rc = writeECores(kMsrPrefetchCtrl, 0x80ULL);
        if (rc == 0) {
            rc = writeECoreTuner4(0x108837ea470906c4ULL, 0x0000171122147800ULL,
                                  0x2800e2860cd0046cULL, 0x0001f9cc00000000ULL);
        }
        break;
    }

    if (rc != 0) {
        st.error = rc;
        return st;
    }
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.opsLog.push_back(std::string("arl_perf_bias=") + presetLabel(preset));
    return st;
}

// --- 3.3 gnr_sp_perf_bias ---

const char *GnrSpPerfBiasTool::presetLabel(GnrSpPerfBiasPreset preset) {
    switch (preset) {
    case GnrSpPerfBiasPreset::GbBias:        return "GB bias";
    case GnrSpPerfBiasPreset::CbBias:        return "CB bias";
    case GnrSpPerfBiasPreset::YCruncher1B:   return "Y-Cruncher 1B";
    case GnrSpPerfBiasPreset::YCruncher2_5B: return "Y-Cruncher 2.5B";
    case GnrSpPerfBiasPreset::GpuPi:         return "GPU Pi";
    case GnrSpPerfBiasPreset::ThreeDMark:    return "3D Mark";
    case GnrSpPerfBiasPreset::SevenZip:      return "7Zip";
    case GnrSpPerfBiasPreset::Default:       return "Default";
    }
    return "Default";
}

std::vector<MsrWriteSpec> GnrSpPerfBiasTool::presetMsrTable(GnrSpPerfBiasPreset preset) {
    switch (preset) {
    case GnrSpPerfBiasPreset::GbBias:
        return {
            {kMsrGnrBias0x6d,  0x0000040040088004ULL},
            {kMsrGnrBias0xcd,  0x0000000000000000ULL},
            {kMsrGnrBias0x1a9, 0x0000000084848483ULL}
        };
    case GnrSpPerfBiasPreset::CbBias:
    case GnrSpPerfBiasPreset::SevenZip: // sevenzip_bias tail-jumps directly to r23_bias
        return {
            {kMsrGnrBias0x6d,  0x0000040040008000ULL},
            {kMsrGnrBias0xcd,  0x0000000000000000ULL},
            {kMsrGnrBias0x1a9, 0x0000000084848484ULL}
        };
    case GnrSpPerfBiasPreset::YCruncher1B:
        return {
            {kMsrGnrBias0x6d,  0x000004004008c000ULL},
            {kMsrGnrBias0xcd,  0x0000000000000000ULL},
            {kMsrGnrBias0x1a9, 0x00000000848a8484ULL}
        };
    case GnrSpPerfBiasPreset::YCruncher2_5B:
        return {
            {kMsrGnrBias0x6d,  0x000004004018c004ULL},
            {kMsrGnrBias0xcd,  0x0000000000000000ULL},
            {kMsrGnrBias0x1a9, 0x0000000081848484ULL}
        };
    case GnrSpPerfBiasPreset::GpuPi:
        return {
            {kMsrGnrBias0xcd,  0x0000000000000000ULL},
            {kMsrGnrBias0x1a9, 0x0000000084838b8aULL}
        };
    case GnrSpPerfBiasPreset::ThreeDMark:
        return {
            {kMsrGnrBias0x6d,  0x0000040040008000ULL},
            {kMsrGnrBias0xcd,  0x0000000000000000ULL},
            {kMsrGnrBias0x1a9, 0x0000000084848483ULL}
        };
    case GnrSpPerfBiasPreset::Default:
        return {
            {kMsrGnrBias0xcd,  0x0000000000000000ULL},
            {kMsrGnrBias0x1a9, 0x0000000084848484ULL}
        };
    }
    return {};
}

ActionStatus GnrSpPerfBiasTool::apply(R8LowLevelBus &bus, const std::vector<unsigned> &cpus,
                                      GnrSpPerfBiasPreset preset,
                                      const std::function<int()> &flushCacheCb,
                                      ExecutionMode mode) {
    (void)mode;
    ActionStatus st;
    if (cpus.empty()) {
        st.error = -EINVAL;
        return st;
    }
    const int genRc = r8RequireIntelGen(bus, kIntelGenGnr);
    if (genRc != 0) {
        st.error = genRc;
        return st;
    }
    if (preset == GnrSpPerfBiasPreset::SevenZip ||
        preset == GnrSpPerfBiasPreset::GpuPi ||
        preset == GnrSpPerfBiasPreset::Default) {
        st.addQuirk("Q19");
    }

    const std::vector<MsrWriteSpec> table = presetMsrTable(preset);
    for (std::size_t t = 0; t < table.size(); ++t) {
        for (std::size_t c = 0; c < cpus.size(); ++c) {
            const int rc = bus.msrWrite(cpus[c], table[t].msr, table[t].value);
            if (rc != 0) { st.error = rc; return st; }
        }
    }

    if (flushCacheCb) {
        const int frc = flushCacheCb();
        if (frc != 0) { st.error = frc; return st; }
    }

    // invalidate_l1: MSR 0x10b |= 1 per core
    for (std::size_t c = 0; c < cpus.size(); ++c) {
        const int rc = rmwMsrMask(bus, cpus[c], kMsrInvalidateL1, 1ULL, 0ULL);
        if (rc != 0) { st.error = rc; return st; }
    }
    // invalidate_llc: MSR 0x98 = 0xffffffffffffffff per core
    for (std::size_t c = 0; c < cpus.size(); ++c) {
        const int rc = bus.msrWrite(cpus[c], kMsrInvalidateLlc, 0xffffffffffffffffULL);
        if (rc != 0) { st.error = rc; return st; }
    }

    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    st.opsLog.push_back(std::string("gnr_sp_perf_bias=") + presetLabel(preset));
    return st;
}

// --- 3.4 intel_hgs ---

ActionStatus IntelHgsTool::probeSupport(R8LowLevelBus &bus, int rowOrMinusOne,
                                        bool &supportedOut, ExecutionMode mode,
                                        unsigned maxPolls) {
    ActionStatus st;
    supportedOut = false;
    if (rowOrMinusOne >= static_cast<int>(kMaxRows) || rowOrMinusOne < -1) {
        st.error = -EINVAL;
        return st;
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        st.error = vendorRc;
        return st;
    }
    std::uint32_t cmd = 0x80000026u;
    if (rowOrMinusOne >= 0) {
        cmd |= (static_cast<std::uint32_t>(rowOrMinusOne & 0xff) << 8);
    }
    OcmbMailbox mb(bus, maxPolls);
    const OcmbResult r = mb.transact(0u, cmd, 0u, true, false, mode, true);
    if (r.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (r.error != 0) {
        st.error = r.error;
        return st;
    }
    supportedOut = (r.statusByte == 0u);
    return st;
}

ActionStatus IntelHgsTool::readRow(R8LowLevelBus &bus, std::uint8_t row, std::uint8_t cls,
                                   HgsRowValue &out, ExecutionMode mode, unsigned maxPolls) {
    ActionStatus st;
    out = HgsRowValue();
    if (row >= kMaxRows || cls >= kMaxClasses) {
        st.error = -EINVAL;
        return st;
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        st.error = vendorRc;
        return st;
    }
    const std::uint32_t cmd = 0x80000026u |
                              (static_cast<std::uint32_t>(row) << 8) |
                              (static_cast<std::uint32_t>(cls) << 16);
    OcmbMailbox mb(bus, maxPolls);
    const OcmbResult r = mb.transact(0u, cmd, 0u, true, false, mode, true);
    if (r.unboundedSpinWitnessed) st.addQuirk("Q11");
    if (r.error != 0) {
        st.error = r.error;
        return st;
    }
    if (mode == ExecutionMode::SafeHardwareWrite && r.statusByte != 0u) {
        st.error = -EIO;
        return st;
    }
    out.row = row;
    out.cls = cls;
    out.perfRaw = static_cast<std::uint8_t>(r.data & 0xffu);
    out.eeRaw = static_cast<std::uint8_t>((r.data >> 8) & 0xffu);
    out.perfOverrideActive = (out.perfRaw != 0u);
    out.eeOverrideActive = (out.eeRaw != 0u);
    return st;
}

ActionStatus IntelHgsTool::writeRow(R8LowLevelBus &bus, const HgsRowWrite &req,
                                    ExecutionMode mode, unsigned maxPolls) {
    ActionStatus st;
    if (req.row >= kMaxRows || req.cls >= kMaxClasses) {
        st.error = -EINVAL;
        return st;
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        st.error = vendorRc;
        return st;
    }
    const std::uint32_t cmd = 0x80000027u |
                              (static_cast<std::uint32_t>(req.row) << 8) |
                              (static_cast<std::uint32_t>(req.cls) << 16);
    const std::uint32_t eax =
        static_cast<std::uint32_t>(req.perfValue) |
        (static_cast<std::uint32_t>(req.eeValue) << 8) |
        (req.perfNoOverride ? (1u << 30) : 0u) |
        (req.eeNoOverride ? (1u << 31) : 0u);

    const bool waitSet = (mode == ExecutionMode::SafeHardwareWrite);
    if (!waitSet) st.addQuirk("Q12");

    OcmbMailbox mb(bus, maxPolls);
    const OcmbResult r = mb.transact(0u, cmd, eax, waitSet, false, mode, false);
    if (r.error != 0) {
        st.error = r.error;
        return st;
    }
    if (waitSet && r.statusByte != 0u) {
        st.error = -EIO;
        return st;
    }
    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

// --- 3.5 intel_perf_metric ---

int IntelPerfMetricTool::isAvailable(R8LowLevelBus &bus, bool &availableOut) {
    availableOut = false;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) return vendorRc;
    std::uint64_t val = 0;
    const int rc = bus.msrRead(0u, kMsrPerfCapabilities, val);
    if (rc != 0) return rc;
    availableOut = ((val >> 15) & 1ULL) != 0ULL;
    return 0;
}

ActionStatus IntelPerfMetricTool::enableCounters(R8LowLevelBus &bus,
                                                 const std::vector<unsigned> &cpus) {
    ActionStatus st;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) { st.error = vendorRc; return st; }
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        const unsigned cpu = cpus[i];
        int rc = rmwMsrMask(bus, cpu, kMsrPerfGlobalCtrl,
                            (0x0001000fULL << 32) | 0x000000ffULL, 0ULL);
        if (rc != 0) { st.error = rc; return st; }
        rc = rmwMsrMask(bus, cpu, kMsrFixedCtrCtrl,
                        (0x00001111ULL << 32) | 0x0000bfffULL, 0ULL);
        if (rc != 0) { st.error = rc; return st; }
        rc = rmwMsrMask(bus, cpu, kMsrPebsEnable,
                        (0x0000000fULL << 32) | 0x000000ffULL, 0ULL);
        if (rc != 0) { st.error = rc; return st; }
        rc = rmwMsrMask(bus, cpu, kMsrPebsDataCfg, 0x1f00000fULL, 0ULL);
        if (rc != 0) { st.error = rc; return st; }
    }
    return st;
}

ActionStatus IntelPerfMetricTool::disableCounters(R8LowLevelBus &bus,
                                                  const std::vector<unsigned> &cpus) {
    ActionStatus st;
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) { st.error = vendorRc; return st; }
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        const unsigned cpu = cpus[i];
        int rc = rmwMsrMask(bus, cpu, kMsrPerfGlobalCtrl,
                            0ULL, (0x0001000fULL << 32) | 0x000000ffULL);
        if (rc != 0) { st.error = rc; return st; }
        rc = rmwMsrMask(bus, cpu, kMsrFixedCtrCtrl,
                        0ULL, (0x00001111ULL << 32) | 0x0000bfffULL);
        if (rc != 0) { st.error = rc; return st; }
        rc = rmwMsrMask(bus, cpu, kMsrPebsEnable,
                        0ULL, (0x0000000fULL << 32) | 0x000000ffULL);
        if (rc != 0) { st.error = rc; return st; }
        rc = rmwMsrMask(bus, cpu, kMsrPebsDataCfg, 0ULL, 0x1f00000fULL);
        if (rc != 0) { st.error = rc; return st; }
    }
    return st;
}

PerfMetricSnapshot IntelPerfMetricTool::sample(R8LowLevelBus &bus,
                                               const std::vector<unsigned> &cpus,
                                               ExecutionMode mode) {
    PerfMetricSnapshot snap;
    snap.overallValues = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
    snap.minValues = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
    snap.maxValues = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};

    if (mode == ExecutionMode::SafeHardwareWrite) {
        // Correct Intel SDM byte order for MSR 0x329 (IA32_PERF_METRICS)
        snap.columnHeaders = {{
            "Retiring%", "Bad_Speculation%", "Frontend_Bound%", "Backend_Bound%",
            "Heavy_Operations%", "Branch_Mispredicts%", "Fetch_Latency%", "Memory_Bound%"
        }};
    } else {
        // Q09: Legacy reversed headers & unscaled raw 0..255 bytes
        snap.status.addQuirk("Q09");
        snap.columnHeaders = {{
            "Mem_Bound", "Frontend_Latency", "Branch_Mispredicts", "Multi_UOPs",
            "Backend_Bound%", "Frontend_bound%", "Bad_Speculation%", "Utilized%"
        }};
    }

    if (cpus.empty()) {
        snap.status.error = -EINVAL;
        return snap;
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        snap.status.error = vendorRc;
        return snap;
    }

    std::array<double, 8> sums = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        std::uint64_t val = 0;
        const int rc = bus.msrRead(cpus[i], kMsrPerfMetrics, val);
        if (rc != 0) {
            snap.status.error = rc;
            return snap;
        }
        PerfMetricThreadSample ts;
        ts.cpuIndex = cpus[i];
        for (unsigned b = 0u; b < 8u; ++b) {
            const std::uint8_t raw = static_cast<std::uint8_t>((val >> (b * 8u)) & 0xffu);
            ts.rawBytes[b] = raw;
            if (mode == ExecutionMode::SafeHardwareWrite) {
                const double pct = static_cast<double>(raw) * (100.0 / 255.0);
                ts.normalizedPct[b] = pct;
                sums[b] += pct;
            } else {
                // Unscaled 0..255 byte value verbatim
                ts.normalizedPct[b] = static_cast<double>(raw);
                sums[b] += static_cast<double>(raw);
            }
        }
        snap.threads.push_back(ts);
    }

    const double denom = static_cast<double>(cpus.size());
    for (std::size_t b = 0; b < 8u; ++b) {
        if (mode == ExecutionMode::FaithfulElfReplay) {
            // Raw ELF intel_perf_metric::pm0_monitor (0x8d64f0):
            // cols 0..3 remain unaveraged SUMS across threads; cols 4..7 average with int truncation.
            if (b < 4u) {
                snap.overallValues[b] = sums[b];
            } else {
                snap.overallValues[b] = static_cast<double>(static_cast<int>(sums[b] / denom));
            }
        } else {
            snap.overallValues[b] = sums[b] / denom;
        }
        if (sampleCount_ == 0u) {
            runningMin_[b] = snap.overallValues[b];
            runningMax_[b] = snap.overallValues[b];
        } else {
            if (snap.overallValues[b] < runningMin_[b]) runningMin_[b] = snap.overallValues[b];
            if (snap.overallValues[b] > runningMax_[b]) runningMax_[b] = snap.overallValues[b];
        }
    }
    ++sampleCount_;
    snap.sampleCount = sampleCount_;
    snap.minValues = runningMin_;
    snap.maxValues = runningMax_;
    return snap;
}

ActionStatus IntelPerfMetricTool::clearStats(ExecutionMode mode) {
    ActionStatus st;
    if (mode == ExecutionMode::FaithfulElfReplay) {
        // Q09: on_pushButton_clicked@0x8d6280 ("Clear Stats") is a 9B no-op in ELF!
        st.addQuirk("Q09");
        return st;
    }
    sampleCount_ = 0u;
    runningMin_ = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
    runningMax_ = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
    return st;
}

// --- 3.6 intel_hedt_window ---

HedtVoltageSkewResult IntelHedtWindowTool::applyVoltageSkew(
    R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
    double targetMv, HedtVoltageSkewMode skewMode, ExecutionMode mode) {
    HedtVoltageSkewResult res;
    if (cores.empty() || !std::isfinite(targetMv) || targetMv <= 0.0 ||
        (mode == ExecutionMode::SafeHardwareWrite && targetMv > 3000.0)) {
        res.status.error = -EINVAL;
        res.status.dialogShown = true;
        res.status.dialogTitle = "Status";
        res.status.dialogBody = "Invalid Settings!";
        return res;
    }

    double maxVid = 0.0;
    for (std::size_t i = 0; i < cores.size(); ++i) {
        if (!std::isfinite(cores[i].fusedVidMv) || cores[i].fusedVidMv < 0.0) {
            res.status.error = -EINVAL;
            res.status.dialogShown = true;
            res.status.dialogTitle = "Status";
            res.status.dialogBody = "Invalid Settings!";
            return res;
        }
        if (cores[i].fusedVidMv > maxVid) maxVid = cores[i].fusedVidMv;
    }
    if (maxVid <= 0.0) {
        res.status.error = -EINVAL;
        res.status.dialogShown = true;
        res.status.dialogTitle = "Status";
        res.status.dialogBody = "Invalid Settings!";
        return res;
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        res.status.error = vendorRc;
        return res;
    }

    OcmbMailbox mb(bus);
    res.computedVoltagesMv.reserve(cores.size());
    for (std::size_t i = 0; i < cores.size(); ++i) {
        const double lin = (cores[i].fusedVidMv / maxVid) * targetMv;
        double outV = lin;
        if (skewMode == HedtVoltageSkewMode::NormalLinearSkew) {
            if (outV < maxVid - 5.0) outV += 5.0;
        } else {
            if (targetMv > lin) {
                const double diff = std::min(targetMv - lin, 1000000.0);
                if (mode == ExecutionMode::FaithfulElfReplay) {
                    // Exact ELF (int)ROUND(diff) / 2 for diff > 0 without integer-division warning.
                    outV = lin + std::floor(std::round(diff) / 2.0);
                } else {
                    outV = lin + (static_cast<double>(diff) / 2.0);
                }
            }
        }
        res.computedVoltagesMv.push_back(outV);
        const double boundedMv = std::min(std::max(outV, 0.0), 1000000.0);
        const int rc = writePerCoreOcmbVoltage(
            mb, cores[i].cpuIndex, static_cast<int>(std::llround(boundedMv)), true, mode, res.status);
        if (rc != 0) {
            res.status.error = rc;
            return res;
        }
    }

    res.status.dialogShown = true;
    if (mode == ExecutionMode::FaithfulElfReplay) {
        res.status.addQuirk("Q14");
        res.status.dialogTitle = "Satus"; // Exact ELF typo
    } else {
        res.status.dialogTitle = "Status";
    }
    res.status.dialogBody = "Applied Voltages!";
    return res;
}

HedtRatioSkewResult IntelHedtWindowTool::applyRatioSkew(
    R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
    std::uint8_t baseRatio, int pctWorst, ExecutionMode mode) {
    HedtRatioSkewResult res;
    if (cores.empty() || baseRatio == 0u) {
        res.status.error = -EINVAL;
        return res;
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        res.status.error = vendorRc;
        return res;
    }
    const int clampedPct = std::min(std::max(pctWorst, 0), 100);
    const std::size_t n = cores.size();
    const unsigned k = static_cast<unsigned>(
        (static_cast<double>(100 - clampedPct) / 100.0) * static_cast<double>(n));
    res.bestCoreCount = k;

    // Rank indices by fused VID ascending (lowest VID = best silicon).
    std::vector<std::size_t> order(n);
    for (std::size_t i = 0; i < n; ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return cores[a].fusedVidMv < cores[b].fusedVidMv;
    });

    const std::uint8_t lowRatio =
        (baseRatio > 1u) ? static_cast<std::uint8_t>(baseRatio - 1u) : 1u;

    std::vector<std::uint8_t> targetPerIndex(n, lowRatio);
    for (std::size_t rank = 0; rank < n; ++rank) {
        targetPerIndex[order[rank]] = (rank < k) ? baseRatio : lowRatio;
    }

    OcmbMailbox mb(bus);
    // percoreoverride_en (OCMB 0x80000014/0x80000015 bit 3) + Wr199 + Wr1AD + Wr1AE
    int rc = writePerCoreOverrideEnable(mb, mode, res.status);
    if (rc != 0) { res.status.error = rc; return res; }

    rc = bus.msrWrite(0u, kMsrPerfCtl, static_cast<std::uint64_t>(baseRatio) << 8);
    if (rc != 0) { res.status.error = rc; return res; }
    rc = bus.msrWrite(0u, kMsrTurboRatioLimit, fillEightBytes(baseRatio));
    if (rc != 0) { res.status.error = rc; return res; }
    rc = bus.msrWrite(0u, kMsrTurboRatioLimit1, fillEightBytes(baseRatio));
    if (rc != 0) { res.status.error = rc; return res; }

    res.perCoreRatios.resize(n, 0u);
    res.maxRatioPcWrites.resize(n, 0u);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint8_t rTarget = targetPerIndex[i];
        res.perCoreRatios[i] = rTarget;
        // Q15: ELF writes rTarget via wrratio_masked, but writes full baseRatio to ALL cores in Wr_150maxratioPC!
        const std::uint8_t maxPcRatio =
            (mode == ExecutionMode::FaithfulElfReplay) ? baseRatio : rTarget;
        if (mode == ExecutionMode::FaithfulElfReplay && rTarget != baseRatio) {
            res.status.addQuirk("Q15");
        }
        res.maxRatioPcWrites[i] = maxPcRatio;

        const OcmbResult getRes = mb.transact(cores[i].cpuIndex, 0x80000010u, 0u, true, false, mode, true);
        if (getRes.error != 0) { res.status.error = getRes.error; return res; }
        const std::uint32_t nextEax = (getRes.data & 0xffffff00u) | maxPcRatio;
        const OcmbResult setRes = mb.transact(cores[i].cpuIndex, 0x80000011u, nextEax, true, false, mode, true);
        if (setRes.error != 0) { res.status.error = setRes.error; return res; }
    }

    res.status.dialogShown = true;
    if (mode == ExecutionMode::FaithfulElfReplay) {
        res.status.addQuirk("Q14");
        res.status.dialogTitle = "Satus";
    } else {
        res.status.dialogTitle = "Status";
    }
    res.status.dialogBody = "Applied Ratios!";
    return res;
}

ActionStatus IntelHedtWindowTool::startHotkeyLoop(bool isHedt, ExecutionMode mode) {
    ActionStatus st;
    (void)isHedt;
    st.addQuirk("Q16");
    if (mode == ExecutionMode::FaithfulElfReplay) {
        st.error = 0;
        st.opsLog.push_back("LinuxNoOpStub:intelhotkeywhileloop");
    } else {
        st.error = -ENOTSUP;
        st.opsLog.push_back("NotSupportedOnLinux:intelhotkeywhileloop");
    }
    return st;
}

// --- 3.7 freq_valid (Tier 2 hidden -- fixes Q02) ---

ActionStatus FreqValidTool::init(R8LowLevelBus &bus, const std::vector<unsigned> &cpus,
                                 ExecutionMode mode) {
    ActionStatus st;
    if (cpus.empty()) {
        st.error = -EINVAL;
        return st;
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        st.error = vendorRc;
        return st;
    }
    int rc = bus.msrRead(cpus[0], kMsrTurboRatioLimit, saved1ad_);
    if (rc != 0) { st.error = rc; return st; }
    rc = bus.msrRead(cpus[0], kMsrTurboRatioLimit1, saved1ae_);
    if (rc != 0) { st.error = rc; return st; }
    rc = bus.msrRead(cpus[0], kMsrAtomTurboLimit, saved650_);
    if (rc != 0) { st.error = rc; return st; }

    saved19a_.clear();
    saved19a_.reserve(cpus.size());
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        std::uint64_t v = 0;
        rc = bus.msrRead(cpus[i], kMsrClockModulation, v);
        if (rc != 0) { st.error = rc; return st; }
        saved19a_.push_back(v);
    }

    // max_out_all_limits (PL1/PL2 + ICCMAX)
    rc = bus.msrWrite(cpus[0], kMsrPkgPowerLimit, 0x00007fff00007fffULL);
    if (rc != 0) { st.error = rc; return st; }
    OcmbMailbox mb(bus);
    const OcmbResult iccGet = mb.transact(cpus[0], 0x80000016u, 0u, true, false, mode, true);
    if (iccGet.error != 0) { st.error = iccGet.error; return st; }
    const OcmbResult iccSet = mb.transact(cpus[0], 0x80000017u, (iccGet.data & 0xfffffc00u) | 0x3ffu,
                                          true, false, mode, true);
    if (iccSet.error != 0) { st.error = iccSet.error; return st; }

    initialized_ = true;
    return st;
}

ActionStatus FreqValidTool::applyValidation(R8LowLevelBus &bus, PlatformEnv &env,
                                            const FreqValidRequest &req, ExecutionMode mode) {
    ActionStatus st;
    if (mode == ExecutionMode::SafeHardwareWrite &&
        (req.baseRatio == 0u || req.validationRatio == 0u)) {
        st.error = -EINVAL;
        return st;
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        st.error = vendorRc;
        return st;
    }

    // 1. Lower all cores to base ratio
    int rc = bus.msrWrite(0u, kMsrTurboRatioLimit, fillEightBytes(req.baseRatio));
    if (rc != 0) { st.error = rc; return st; }
    if (req.isHybrid) {
        rc = bus.msrWrite(0u, kMsrAtomTurboLimit, fillEightBytes(20u));
        if (rc != 0) { st.error = rc; return st; }
    }

    OcmbMailbox mb(bus);
    // Target core validation ratio
    {
        const OcmbResult getRes = mb.transact(req.targetCpuIndex, 0x80000010u, 0u, true, false, mode, true);
        if (getRes.error != 0) { st.error = getRes.error; return st; }
        const OcmbResult setRes = mb.transact(req.targetCpuIndex, 0x80000011u,
                                              (getRes.data & 0xffffff00u) | req.validationRatio,
                                              true, false, mode, true);
        if (setRes.error != 0) { st.error = setRes.error; return st; }
    }

    // 2. Q02: find_window_from_name("cpuz_x64.exe")@0x16ca0f is a 4-byte `endbr64` with NO `ret`
    // that falls straight into operator delete -> guaranteed SIGSEGV on Linux!
    if (mode == ExecutionMode::FaithfulElfReplay) {
        st.addQuirk("Q02");
        lastWindowFound_ = false;
        st.opsLog.push_back("UbFallthroughStub:find_window_from_name");
    } else {
        lastWindowFound_ = env.findWindowByName(req.targetWindowName);
        st.opsLog.push_back(std::string("find_window_safe=") + (lastWindowFound_ ? "true" : "false"));
    }

    // 3. Spike Wr1AD + OCMB max ratio to validation ratio, wait exact delays, call keyf7, restore base.
    rc = bus.msrWrite(0u, kMsrTurboRatioLimit, fillEightBytes(req.validationRatio));
    if (rc != 0) { st.error = rc; return st; }
    rc = bus.clock().delayUs(kSpikeDelay1Us);
    if (rc != 0) { st.error = rc; return st; }
    (void)env.sendHotkeyF7(); // -ENOTSUP on Linux; non-fatal to restore sequence
    rc = bus.clock().delayUs(kSpikeDelay2Us);
    if (rc != 0) { st.error = rc; return st; }
    rc = bus.clock().delayUs(kSpikeDelay3Us);
    if (rc != 0) { st.error = rc; return st; }
    rc = bus.clock().delayUs(kSpikeDelay4Us);
    if (rc != 0) { st.error = rc; return st; }

    rc = bus.msrWrite(0u, kMsrTurboRatioLimit, fillEightBytes(req.baseRatio));
    if (rc != 0) { st.error = rc; return st; }

    st.dialogShown = true;
    st.dialogTitle = "Write";
    st.dialogBody = "Applied!";
    return st;
}

ActionStatus FreqValidTool::closeRestore(R8LowLevelBus &bus, const std::vector<unsigned> &cpus,
                                         bool restoreRingDownbin, ExecutionMode mode) {
    ActionStatus st;
    if (!initialized_ || cpus.empty()) {
        st.error = -EINVAL;
        return st;
    }
    const int vendorRc = r8RequireIntelCpu(bus);
    if (vendorRc != 0) {
        st.error = vendorRc;
        return st;
    }
    int rc = bus.msrWrite(cpus[0], kMsrTurboRatioLimit, saved1ad_);
    if (rc != 0) { st.error = rc; return st; }
    rc = bus.msrWrite(cpus[0], kMsrTurboRatioLimit1, saved1ae_);
    if (rc != 0) { st.error = rc; return st; }
    rc = bus.msrWrite(cpus[0], kMsrAtomTurboLimit, saved650_);
    if (rc != 0) { st.error = rc; return st; }

    if (restoreRingDownbin) {
        OcmbMailbox mb(bus);
        rc = writeRingDownbinDisable(mb, false, mode, st);
        if (rc != 0) { st.error = rc; return st; }
    }

    // Clear MSR 0x19a bits 0, 1, 4 (eax &= 0xffffffec -> &= ~0x13ULL) on every logical CPU.
    for (std::size_t i = 0; i < cpus.size(); ++i) {
        rc = rmwMsrMask(bus, cpus[i], kMsrClockModulation, 0ULL, kMsr19aClearMask);
        if (rc != 0) { st.error = rc; return st; }
    }
    return st;
}

// --- 3.8 intel_report_ui (Tier 2 hidden) ---

const std::array<const char *, 15> &IntelReportUiTool::gnrSpReportSectionNames() {
    static const std::array<const char *, 15> kNames = {{
        "print_pcu",
        "print_sst_config",
        "print_ufs_config",
        "print_rapl_config",
        "print_pem_config",
        "print_pmax_config",
        "print_fhm_config",
        "print_misc_ctl_config",
        "print_tpmi_info_config",
        "print_csr_all_config",
        "print_csr_compute_config",
        "print_csr_pkg_root_config",
        "get_clipping",
        "get_pm0",
        "get_plr_clipping"
    }};
    return kNames;
}

IntelReportOutput IntelReportUiTool::generateReport(const IntelReportInputs &in,
                                                    PlatformMemCfgSeam *gnrMemCfg) {
    IntelReportOutput out;
    if (in.vrVoltLimitMv < 1520) out.concerns.push_back("VR Volt Limit maybe too low");
    if (!in.pl1Maxed)            out.concerns.push_back("PL1 not maxed out");
    if (!in.pl2Maxed)            out.concerns.push_back("PL2 not maxed out");
    if (!in.tauMaxed)            out.concerns.push_back("TAU not maxed out");
    if (!in.iccmaxDisabled)      out.concerns.push_back("iccmax not disabled");
    if (!in.iccmaxMaxed)         out.concerns.push_back("iccmax not maxed out");
    if (!in.hwGuidedSchEnabled)  out.concerns.push_back("HWGuidedSch Not Enabled");
    if (!in.rthDisabled)         out.concerns.push_back("RTH Not Disabled");
    if (!in.dynamicMemEnabled)   out.concerns.push_back("Dynamic_Mem Not Enabled");
    if (!in.vrIccmaxMaxed)       out.concerns.push_back("VR ICCMax not Maxed");
    if (!in.vrFastIccmaxMaxed)   out.concerns.push_back("VR Fast ICCMax not Maxed");
    if (in.vrTdcEnabled)         out.concerns.push_back("VR TDC is Enabled");
    if (!in.pppOverride)         out.concerns.push_back("Power Performance Platform NOT Override");
    if (!in.eeTurboDisabled)     out.concerns.push_back("EE_Turbo Not Disabled");
    if (!in.ringEeDisabled)      out.concerns.push_back("Ring_EE Not Disabled");
    if (!in.iaCepDisabled)       out.concerns.push_back("IA_CEP Not Disabled");

    std::ostringstream oss;
    oss << "Intel Report\n";
    oss << "CPU: " << in.cpuBrand << "\n";
    oss << "Motherboard: " << in.motherboard << "\n";
    oss << "---------------------------------------------------------------OC Concerns--------------------------------------------------------\n";
    for (std::size_t i = 0; i < out.concerns.size(); ++i) {
        oss << out.concerns[i] << '\n';
    }

    if (in.isGnrSp && gnrMemCfg) {
        std::vector<std::pair<std::string, std::string> > sections;
        const int rc = gnrMemCfg->printGnrReportSections(sections);
        if (rc != 0) {
            out.status.error = rc;
            return out;
        }
        for (std::size_t i = 0; i < sections.size(); ++i) {
            out.gnrSectionNames.push_back(sections[i].first);
            oss << "[" << sections[i].first << "]\n" << sections[i].second << "\n";
        }
    }

    out.fullReportText = oss.str();
    return out;
}

ActionStatus IntelReportUiTool::saveReport(ProfileStore &store, const std::string &reportText,
                                           const std::string &targetPath, ExecutionMode mode) {
    ActionStatus st;
    std::string finalPath = targetPath.empty() ? std::string("report.txt") : targetPath;
    if (mode == ExecutionMode::FaithfulElfReplay) {
        st.addQuirk("Q20");
        finalPath = "report.txt";
    }
    const std::vector<std::uint8_t> bytes(reportText.begin(), reportText.end());
    const int rc = store.writeBytes(finalPath, bytes);
    if (rc != 0) {
        st.error = rc;
        return st;
    }
    st.dialogShown = true;
    st.dialogTitle = "Save";
    st.dialogBody = "Saved to " + finalPath;
    return st;
}

// --- 3.9 arc_oc (Tier 2 hidden -- fixes Q01) ---

ActionStatus ArcOcTool::init(IgclAdapter &igcl, ExecutionMode mode) {
    ActionStatus st;
    initialized_ = false;
    adapterCount_ = 0u;
    lastIgclResult_ = igcl.init();
    if (lastIgclResult_ != kCtlResultSuccess) {
        st.error = -ENODEV;
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "No Device!";
        if (mode == ExecutionMode::FaithfulElfReplay) {
            st.addQuirk("Q01");
            st.fatalExitRequested = true;
            st.fatalExitCode = 0;
        }
        return st;
    }

    lastIgclResult_ = igcl.enumerateAndWaive(adapterCount_);
    if (lastIgclResult_ != kCtlResultSuccess || adapterCount_ == 0u) {
        st.error = -ENODEV;
        st.dialogShown = true;
        st.dialogTitle = "Error";
        st.dialogBody = "No Device!";
        if (mode == ExecutionMode::FaithfulElfReplay) {
            st.addQuirk("Q01");
            st.fatalExitRequested = true;
            st.fatalExitCode = 0;
        }
        return st;
    }

    lastIgclResult_ = igcl.getProperties(props_);
    if (lastIgclResult_ != kCtlResultSuccess) {
        st.error = -EIO;
        return st;
    }
    lastIgclResult_ = igcl.getState(state_);
    if (lastIgclResult_ != kCtlResultSuccess) {
        st.error = -EIO;
        return st;
    }
    initialized_ = true;
    return st;
}

ActionStatus ArcOcTool::refresh(IgclAdapter &igcl, std::string &summaryOut) {
    ActionStatus st;
    summaryOut.clear();
    if (!initialized_) {
        st.error = -ENODEV;
        return st;
    }
    lastIgclResult_ = igcl.getProperties(props_);
    if (lastIgclResult_ != kCtlResultSuccess) { st.error = -EIO; return st; }
    lastIgclResult_ = igcl.getState(state_);
    if (lastIgclResult_ != kCtlResultSuccess) { st.error = -EIO; return st; }

    std::ostringstream oss;
    oss << "FreqOffset=" << formatFixed(state_.freqOffsetMhz, 1)
        << "MHz VoltOffset=" << formatFixed(state_.voltOffsetV, 3)
        << "V Power=" << formatFixed(state_.powerLimitW, 1)
        << "W Temp=" << formatFixed(state_.tempLimitC, 1) << "C";
    summaryOut = oss.str();
    return st;
}

ActionStatus ArcOcTool::apply(IgclAdapter &igcl, const ArcOcApplyRequest &req, ExecutionMode mode) {
    ActionStatus st;
    if (!initialized_) {
        st.error = -ENODEV;
        return st;
    }
    if (mode == ExecutionMode::SafeHardwareWrite) {
        if (!std::isfinite(req.freqOffsetMhz) || !std::isfinite(req.voltOffsetV) ||
            !std::isfinite(req.lockFreqMhz) || !std::isfinite(req.lockVoltV) ||
            !std::isfinite(req.powerLimitW) || !std::isfinite(req.tempLimitC)) {
            st.error = -EINVAL;
            return st;
        }
    }

    IgclOcState target;
    target.freqOffsetMhz = req.freqOffsetMhz;
    target.voltOffsetV = req.voltOffsetV;
    target.lockFreqMhz = req.lockFreqMhz;
    target.lockVoltV = req.lockVoltV;
    target.lockVoltMvScaled = req.lockVoltV * 1000.0;
    target.powerLimitW = req.powerLimitW;
    target.powerLimitMwScaled = req.powerLimitW * 1000.0;
    target.tempLimitC = req.tempLimitC;

    lastIgclResult_ = igcl.applyState(target, req.useLock);
    if (lastIgclResult_ != kCtlResultSuccess) {
        st.error = -EIO;
        return st;
    }
    state_ = target;
    st.dialogShown = true;
    st.dialogTitle = "Apply";
    st.dialogBody = "Applied!";
    return st;
}

void ArcOcTool::close(IgclAdapter &igcl) {
    igcl.close();
    initialized_ = false;
}

} // namespace r84_s04b

// ============================================================================
// 4. Modular Board Panel Registry Export (`octool::core::r84S04bActions`)
// ============================================================================

namespace {

using capture_json::Json;
using capture_json::check;
using namespace r84_s04b;

void pushField(BoardPanelResult &r, const char *ctrl, const char *lbl, const std::string &val) {
    r.fields.emplace_back(ctrl, lbl, val, val);
}

ExecutionMode parseMode(const Json &in) {
    if (in.has("mode") && in.at("mode").kind == Json::String && in.at("mode").text == "replay") {
        return ExecutionMode::FaithfulElfReplay;
    }
    return ExecutionMode::SafeHardwareWrite;
}

double jsonNumber(const Json &v) {
    check(v.kind == Json::Number && !v.text.empty(), "Expected numeric JSON field");
    char *endPtr = nullptr;
    const double d = std::strtod(v.text.c_str(), &endPtr);
    check(endPtr == v.text.c_str() + v.text.size() && std::isfinite(d), "Invalid finite number");
    return d;
}

int jsonIntInRange(const Json &v, int minVal, int maxVal) {
    const double d = jsonNumber(v);
    check(d >= static_cast<double>(minVal) && d <= static_cast<double>(maxVal) &&
          std::floor(d) == d, "Integer JSON field out of range");
    return static_cast<int>(d);
}

unsigned jsonUintInRange(const Json &v, unsigned minVal, unsigned maxVal) {
    const double d = jsonNumber(v);
    check(d >= static_cast<double>(minVal) && d <= static_cast<double>(maxVal) &&
          std::floor(d) == d, "Unsigned JSON field out of range");
    return static_cast<unsigned>(d);
}

void rejectReadOnlyEdits(const std::map<std::string, std::string> *edits) {
    check(!edits || edits->empty(), "Read-only S04b action rejects edits");
}

void decodeAdlXocAction(const Json &in, BoardPanelResult &r,
                        const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected adl_xoc JSON object");
    const bool risky = in.has("xoc_risky") && in.at("xoc_risky").text == "true";
    const int tempC = in.has("core0_temp_c") ? jsonIntInRange(in.at("core0_temp_c"), -273, 200) : 25;
    const int vcore = in.has("vcore_mv") ? jsonIntInRange(in.at("vcore_mv"), 0, 5000) : 1300;
    const bool triggers = risky && tempC == 0 &&
                          vcore > AdlXocController::kPatchMinExclusiveMv &&
                          vcore <= AdlXocController::kPatchMaxInclusiveMv;
    pushField(r, "checkBox", "XOC! Risky!", risky ? "true" : "false");
    pushField(r, "patchit", "LN2 2050mV Patch Active", triggers ? "true" : "false");
    pushField(r, "vcore", "VCore (mV)", std::to_string(vcore));
    r.detail = "adl_xoc decoded";
}

void decodeArlXocAction(const Json &in, BoardPanelResult &r,
                        const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected arl_xoc JSON object");
    const ExecutionMode mode = parseMode(in);
    const int v1p8 = in.has("v1p8_mv") ? jsonIntInRange(in.at("v1p8_mv"), 0, 5000) : 1800;
    std::uint8_t enc = 0u;
    const int rc = encodeEcSmbus1p8V(v1p8, enc, mode);
    r.error = rc;
    pushField(r, "ec_1p8_enc", "EC-SMBus 0x22:1 Encoded", std::to_string(static_cast<unsigned>(enc)));
    pushField(r, "q04_target", "ECoreV Target Domain",
              mode == ExecutionMode::SafeHardwareWrite ? "E-core (fixed)" : "P-core (Q04 replay)");
    r.detail = "arl_xoc decoded";
}

void decodeGnrXocAction(const Json &in, BoardPanelResult &r,
                        const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected gnr_xoc JSON object");
    const ExecutionMode mode = parseMode(in);
    const double freq = in.has("freq_mhz") ? jsonNumber(in.at("freq_mhz")) : 5500.0;
    const double fusedRatio = in.has("fused_ratio") ? jsonNumber(in.at("fused_ratio")) : 48.0;
    const double fusedVid = in.has("fused_vid_mv") ? jsonNumber(in.at("fused_vid_mv")) : 1050.0;
    const double opt = in.has("optimism_scale") ? jsonNumber(in.at("optimism_scale")) : 100.0;
    check(freq >= 0.0 && freq <= 20000.0 && fusedRatio >= 0.0 && fusedRatio <= 200.0 &&
          fusedVid >= 0.0 && fusedVid <= 5000.0 && opt > 0.0 && opt <= 1000.0,
          "gnr_xoc numeric input out of range");
    int branch = 0;
    int perr = 0;
    bool q08 = false;
    const double v = GnrXocController::predictMinus110CR23Voltage(
        freq, fusedRatio, fusedVid, opt, 5500.0, 5800.0, mode, branch, perr, q08);
    r.error = perr;
    const double boundedV = std::isfinite(v) ? std::min(std::max(v, -1000000.0), 1000000.0) : 0.0;
    pushField(r, "r23_pred_mv", "-110C R23 Predicted mV",
              std::to_string(static_cast<int>(std::llround(boundedV))));
    pushField(r, "r23_branch", "Curve Branch", std::to_string(branch));
    r.detail = "gnr_xoc decoded";
}

void decodeNvlXocAction(const Json &in, BoardPanelResult &r,
                        const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected nvl_xoc JSON object");
    const int checkVrm = in.has("checkvrm") ? jsonIntInRange(in.at("checkvrm"), 0, 255) : 0;
    const int reqVcore = in.has("vcore_mv") ? jsonIntInRange(in.at("vcore_mv"), 0, 5000) : 1350;
    const int clamped = std::min(reqVcore, NvlXocController::kMaxVcoreMv);
    const std::uint16_t vrmId = NvlXocController::selectVrmParentId(checkVrm);
    char idBuf[16];
    std::snprintf(idBuf, sizeof(idBuf), "0x%04x", static_cast<unsigned>(vrmId));
    pushField(r, "vrm_parent", "VRM_PARENT ID", idBuf);
    pushField(r, "vcore_clamped", "VCore Clamped (<=2400mV)", std::to_string(clamped));
    r.detail = "nvl_xoc decoded";
}

void decodeIntelPm0Action(const Json &in, BoardPanelResult &r,
                          const std::map<std::string, std::string> *edits) {
    check(in.kind == Json::Object, "Expected intel_pm0 JSON object");
    rejectReadOnlyEdits(edits);
    const double rawBclk = in.has("bclk_mhz") ? jsonNumber(in.at("bclk_mhz")) : 0.0;
    check(rawBclk >= 0.0 && rawBclk <= 1000.0, "intel_pm0 bclk_mhz out of range");
    const double effBclk = (rawBclk == 0.0) ? 100.0 : rawBclk;
    pushField(r, "interval_ms", "Poll Interval (ms)", std::to_string(IntelPm0Monitor::kPollIntervalMs));
    pushField(r, "bclk_mhz", "Effective BCLK (MHz)", std::to_string(static_cast<int>(std::llround(effBclk))));
    r.detail = "intel_pm0 decoded";
}

void decodeIntelPm2Action(const Json &in, BoardPanelResult &r,
                          const std::map<std::string, std::string> *edits) {
    check(in.kind == Json::Object, "Expected intel_pm2 JSON object");
    rejectReadOnlyEdits(edits);
    const ExecutionMode mode = parseMode(in);
    pushField(r, "ocmb_bound", "OCMB 0x1c Poll Bound",
              mode == ExecutionMode::SafeHardwareWrite ? std::to_string(kDefaultOcmbMaxPolls) : "unbounded (Q11)");
    r.detail = "intel_pm2 decoded";
}

void decodeIntelPm3Action(const Json &in, BoardPanelResult &r,
                          const std::map<std::string, std::string> *edits) {
    check(in.kind == Json::Object, "Expected intel_pm3 JSON object");
    rejectReadOnlyEdits(edits);
    const unsigned tick = in.has("tick") ? jsonUintInRange(in.at("tick"), 0u, 1000000000u) : 0u;
    const bool polls1c = (tick % IntelPm3Monitor::kOcmb1cTickModulus) == 0u;
    pushField(r, "ocmb1c_tick", "Polls OCMB 0x1c This Tick", polls1c ? "true" : "false");
    pushField(r, "ocmb1c_cap", "OCMB 0x1c Max Polls", std::to_string(IntelPm3Monitor::kOcmb1cMaxPolls));
    r.detail = "intel_pm3 decoded";
}

void decodeIntelPerfBiasAction(const Json &in, BoardPanelResult &r,
                               const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected intel_perfbias JSON object");
    const bool enabled = in.has("enabled") && in.at("enabled").text == "true";
    pushField(r, "msr_0x48_bit1", "MSR 0x48 STIBP Bit 1", enabled ? "1" : "0");
    r.detail = "intel_perfbias decoded";
}

void decodeArlPerfBiasAction(const Json &in, BoardPanelResult &r,
                             const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected arl_perf_bias JSON object");
    const int idx = in.has("preset_index") ? jsonIntInRange(in.at("preset_index"), 0, 7) : 7;
    const ArlPerfBiasPreset p = static_cast<ArlPerfBiasPreset>(idx);
    pushField(r, "preset", "ARL Perf Bias Preset", ArlPerfBiasTool::presetLabel(p));
    r.detail = "arl_perf_bias decoded";
}

void decodeGnrSpPerfBiasAction(const Json &in, BoardPanelResult &r,
                               const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected gnr_sp_perf_bias JSON object");
    const int idx = in.has("preset_index") ? jsonIntInRange(in.at("preset_index"), 0, 7) : 7;
    const GnrSpPerfBiasPreset p = static_cast<GnrSpPerfBiasPreset>(idx);
    const auto table = GnrSpPerfBiasTool::presetMsrTable(p);
    pushField(r, "preset", "GNR-SP Perf Bias Preset", GnrSpPerfBiasTool::presetLabel(p));
    pushField(r, "msr_writes", "Preset MSR Count", std::to_string(table.size()));
    r.detail = "gnr_sp_perf_bias decoded";
}

void decodeIntelHgsAction(const Json &in, BoardPanelResult &r,
                          const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected intel_hgs JSON object");
    const unsigned row = in.has("row") ? jsonUintInRange(in.at("row"), 0u, 11u) : 0u;
    const unsigned cls = in.has("class") ? jsonUintInRange(in.at("class"), 0u, 3u) : 0u;
    const std::uint32_t getCmd = 0x80000026u | ((row & 0xffu) << 8) | ((cls & 0xffu) << 16);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08x", static_cast<unsigned>(getCmd));
    pushField(r, "hgs_get_cmd", "OCMB HGS GET Command", buf);
    r.detail = "intel_hgs decoded";
}

void decodeIntelPerfMetricAction(const Json &in, BoardPanelResult &r,
                                 const std::map<std::string, std::string> *edits) {
    check(in.kind == Json::Object, "Expected intel_perf_metric JSON object");
    rejectReadOnlyEdits(edits);
    const ExecutionMode mode = parseMode(in);
    const unsigned rawByte0 = in.has("raw_byte0") ? jsonUintInRange(in.at("raw_byte0"), 0u, 255u) : 0u;
    if (mode == ExecutionMode::SafeHardwareWrite) {
        const double pct = static_cast<double>(rawByte0 & 0xffu) * (100.0 / 255.0);
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.2f%%", pct);
        pushField(r, "col0", "Retiring%", buf);
    } else {
        pushField(r, "col0", "Mem_Bound (Q09 raw)", std::to_string(rawByte0 & 0xffu));
    }
    r.detail = "intel_perf_metric decoded";
}

void decodeIntelHedtWindowAction(const Json &in, BoardPanelResult &r,
                                 const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected intel_hedt_window JSON object");
    const unsigned n = in.has("core_count") ? jsonUintInRange(in.at("core_count"), 1u, 512u) : 8u;
    const int pct = in.has("pct_worst") ? jsonIntInRange(in.at("pct_worst"), 0, 100) : 25;
    const unsigned k = static_cast<unsigned>(((100.0 - pct) / 100.0) * static_cast<double>(n));
    pushField(r, "best_cores", "Best Core Count (k)", std::to_string(k));
    r.detail = "intel_hedt_window decoded";
}

void decodeFreqValidAction(const Json &in, BoardPanelResult &r,
                           const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected freq_valid JSON object");
    const ExecutionMode mode = parseMode(in);
    pushField(r, "q02_window_finder", "Window Finder Guard",
              mode == ExecutionMode::SafeHardwareWrite ? "injected_seam_safe" : "ub_fallthrough_witness");
    r.detail = "freq_valid decoded";
}

void decodeIntelReportUiAction(const Json &in, BoardPanelResult &r,
                               const std::map<std::string, std::string> *edits) {
    check(in.kind == Json::Object, "Expected intel_report_ui JSON object");
    rejectReadOnlyEdits(edits);
    IntelReportInputs ri;
    if (in.has("vr_volt_limit_mv")) {
        ri.vrVoltLimitMv = jsonIntInRange(in.at("vr_volt_limit_mv"), 0, 5000);
    }
    if (in.has("pl1_maxed")) ri.pl1Maxed = (in.at("pl1_maxed").text == "true");
    const IntelReportOutput rep = IntelReportUiTool::generateReport(ri, nullptr);
    pushField(r, "concern_count", "OC Concern Count", std::to_string(rep.concerns.size()));
    r.detail = "intel_report_ui decoded";
}

void decodeArcOcAction(const Json &in, BoardPanelResult &r,
                       const std::map<std::string, std::string> *) {
    check(in.kind == Json::Object, "Expected arc_oc JSON object");
    const ExecutionMode mode = parseMode(in);
    LinuxStubIgclAdapter stub;
    ArcOcTool tool;
    const ActionStatus st = tool.init(stub, mode);
    r.error = st.error;
    pushField(r, "igcl_init_rc", "IGCL Init Result", "0x40000026");
    pushField(r, "fatal_exit_requested", "Q01 Fatal exit(0) Requested",
              st.fatalExitRequested ? "true" : "false");
    r.detail = "arc_oc decoded";
}

} // namespace

PanelActionTable r84S04bActions() {
    static const PanelAction kActions[] = {
        {"z790",   "adl_xoc",           true,  decodeAdlXocAction},
        {"arl",    "arl_xoc",           true,  decodeArlXocAction},
        {"global", "gnr_xoc",           true,  decodeGnrXocAction},
        {"nvl",    "nvl_xoc",           true,  decodeNvlXocAction},
        {"global", "intel_pm0",         false, decodeIntelPm0Action},
        {"global", "intel_pm2",         false, decodeIntelPm2Action},
        {"nvl",    "intel_pm3",         false, decodeIntelPm3Action},
        {"global", "intel_perfbias",    true,  decodeIntelPerfBiasAction},
        {"arl",    "arl_perf_bias",     true,  decodeArlPerfBiasAction},
        {"global", "gnr_sp_perf_bias",  true,  decodeGnrSpPerfBiasAction},
        {"global", "intel_hgs",         true,  decodeIntelHgsAction},
        {"global", "intel_perf_metric", false, decodeIntelPerfMetricAction},
        {"global", "intel_hedt_window", true,  decodeIntelHedtWindowAction},
        {"global", "freq_valid",        true,  decodeFreqValidAction},
        {"global", "intel_report_ui",   false, decodeIntelReportUiAction},
        {"global", "arc_oc",            true,  decodeArcOcAction}
    };
    return PanelActionTable{kActions, sizeof(kActions) / sizeof(kActions[0])};
}

} } // namespace octool::core
