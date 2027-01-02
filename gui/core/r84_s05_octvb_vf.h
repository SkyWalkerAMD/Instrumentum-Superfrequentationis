// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace core {

// Explicit dual-mode execution contract separating safe live hardware writes
// from forensic Linux R8 ELF quirk replay.
enum class S05ExecutionMode {
    SafeHardwareWrite,  // Default: fixes all 22 verified S05 hazards & quirks
    FaithfulElfReplay   // Opt-in: matches raw New-ELF bitfields, formulas & quirks
};

enum class S05IntelGen {
    LegacyCml,          // octvb, vfpoints
    AdlRplRkl,          // octvb3, vfpoints
    ArrowLake,          // octvb4 (OCTVB_ARL), vf_points_arl
    NovaLake,           // octvb5 (OCTVB_NVL), vf_points_nvl, dual-tile vfpoints_ring
    SprHedt             // SPR-WS / EMR / GNR-SP Xeon HEDT (OCMB 0x01 / domain 0x10)
};

// Read-only Intel host/generation detection result (CPUID leaf 1 first; 0 PCI ops
// on known models or unpopulated mocks; single PCI 00:00.0+0x00 fallback only on
// unrecognized models).
struct S05HostInfo {
    bool detected = false;
    S05IntelGen detectedGen = S05IntelGen::AdlRplRkl;
    bool isServerHedt = false;
    bool hasClientHostBridgeCapid0b = true;
    std::uint32_t cpuidLeaf1Eax = 0u;
    std::uint8_t cpuFamily = 0u;
    std::uint8_t cpuModel = 0u;
    std::uint8_t cpuStepping = 0u;
    std::uint16_t hostBridgeDid = 0u;
    std::string platformTag = "unknown";
};

int s05DetectIntelHost(R8LowLevelBus &bus, S05HostInfo &out);

// ---------------------------------------------------------------------------
// 1. Bounded OC Mailbox (MSR 0x150), PCode Mailbox (0x607/0x608) & Telemetry
// ---------------------------------------------------------------------------
struct OcmbLimits {
    unsigned maxBusyPolls = 10000;
    std::uint32_t pollDelayUs = 10;
};

struct OcmbReply {
    int error = 0;                 // 0, -ETIMEDOUT, -ECANCELED, -EIO, -EINVAL
    std::uint8_t status = 0;       // hi32[7:0] (0 == OC mailbox success)
    std::uint32_t dataLo = 0;      // lo32
    std::uint32_t cmdHi = 0;       // final hi32 readback
    unsigned polls = 0;
};

OcmbReply s05OcmbTransfer(R8LowLevelBus &bus, unsigned cpu,
                          std::uint32_t cmdHi, std::uint32_t dataLo,
                          bool pollCompletion, const OcmbLimits &limits = OcmbLimits());

int s05PcodeMailboxRead(R8LowLevelBus &bus, std::uint32_t cmd,
                        std::uint32_t &dataOut, std::uint32_t delayUs = 1000);

// Shared MSR 0x150 / 0x607-0x608 / 0x196 / MMIO 0x5f60 helpers
int s05ReadOctvbSupport(R8LowLevelBus &bus, bool &supportedOut,
                        const OcmbLimits &limits = OcmbLimits());

int s05SetTvbClip(R8LowLevelBus &bus, bool enableClip,
                  const OcmbLimits &limits = OcmbLimits());

int s05SetRingDownbinDisable(R8LowLevelBus &bus, bool disable,
                             S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite,
                             const OcmbLimits &limits = OcmbLimits());

int s05SetVoltOptDisable(R8LowLevelBus &bus, bool disable,
                         S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite,
                         const OcmbLimits &limits = OcmbLimits());

int s05SetPerCoreOverride(R8LowLevelBus &bus, bool enable,
                          const OcmbLimits &limits = OcmbLimits());

// Rd_intel_bclk_ocmb (0x37e460): cmd 0x80000005, lo32 / 1000.0f
int s05ReadIntelBclkOcmb(R8LowLevelBus &bus, double &bclkMhzOut,
                         S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite,
                         const OcmbLimits &limits = OcmbLimits());

// Rd_intel_socbclk (0x241670): MMIO 0x5f60, raw / 1000.0 (fallback 100.0 if <20 or >700)
int s05ReadIntelSocBclk(R8LowLevelBus &bus, std::uint64_t mmioBase,
                        double &bclkMhzOut);

// Get_ACDCLL (0x37d150): PCode 0x80000118 -> {ac_ll_mOhm, dc_ll_mOhm} (1000 * 2^-20)
int s05ReadAcDcLoadlineMohm(R8LowLevelBus &bus, double &acMohmOut,
                            double &dcMohmOut);

// Rd_Core_Pll_Ratio_Voltage_New (0x38fac0): MSR 0x196 -> lo[15:0]*16.67 MHz, lo[31:16]*2.5 mV
void s05DecodeMsr196PllVoltage(std::uint64_t rawMsr196, double &freqMhzOut, int &voltMvOut);
int s05ReadCorePllRatioVoltage(R8LowLevelBus &bus, unsigned cpu,
                               double &freqMhzOut, int &voltMvOut);

// NVL_MEM_CFG::Get/Set_OcTurboRatioLimits (0x2cae60 / 0x24d810): OCMB 0x2a / 0x2b (bit 28 commit on slot 7)
int s05GetNvlOcTurboRatioLimits(R8LowLevelBus &bus, bool isEcore, int cu,
                                std::vector<int> &ratiosOut,
                                std::vector<int> &coreCountsOut,
                                const OcmbLimits &limits = OcmbLimits());

int s05SetNvlOcTurboRatioLimits(R8LowLevelBus &bus, bool isEcore, int cu,
                                const std::vector<int> &ratios,
                                const std::vector<int> &coreCounts,
                                const OcmbLimits &limits = OcmbLimits());

// NVL_MEM_CFG::set_ufs_min_max_ratio (0x24d580): per-CU MSR 0x620 RMW preserving bits [63:16]
int s05SetNvlUfsMinMaxRatio(R8LowLevelBus &bus, unsigned cpu,
                            int minRatio, int maxRatio);

// Per-core ratio limits (ELF wrratio 0x386060): OCMB 0x8000001c GET / 0x8000001d SET
int s05WritePerCoreRatioLimits(R8LowLevelBus &bus, S05IntelGen gen, int computeUnit,
                               const std::vector<std::uint32_t> &coreIds,
                               const std::vector<int> &ratios,
                               S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite,
                               const OcmbLimits &limits = OcmbLimits());

// ---------------------------------------------------------------------------
// 2. Bit-Exact S11.0.10 VF Offset Codec (Safe vs FaithfulElfReplay)
// ---------------------------------------------------------------------------
enum class VfCodecVariant {
    SafeExact,              // True 11-bit two's complement, round-to-nearest
    ElfLegacyCoreTrunc,     // check_vfpt() (0x39ea20) & Wr_VFPoint_offset (0x382190)
    ElfRoundingWithSub1,    // check_vfpt_ring/percore/nvl & Wr_VFPoint_offset_{ring,percore,nvl}
    ElfRoundingWithCallerP1 // ARL/NVL UI path: mv > 0 -> mv + 1 before ElfRoundingWithSub1
};

int s05ElfInvertBits(int mag10); // Exact 0x398220 emulation
int s05DecodeVfOffsetMv(std::uint32_t lo32, VfCodecVariant variant);
int s05EncodeVfOffsetLo32(int mv, VfCodecVariant variant, std::uint32_t &lo32Out);

// ---------------------------------------------------------------------------
// 3. R8 Launch Routing & Lifecycle Guards (All 3 R8 OLD->NEW Semantic Deltas)
// ---------------------------------------------------------------------------
struct S05LaunchDecision {
    int error = 0;                // 0, -EACCES, -ENOTSUP
    bool opened = false;
    bool openedSecondaryRing = false;
    std::string primaryWindow;    // "octvb", "octvb3", "octvb4", "octvb5", "vfpoints", "vf_points_arl", "vf_points_nvl", "intel_vf_curve"
    std::string secondaryWindow;  // "vfpoints_ring" (if applicable)
    std::string dialogTitle;
    std::string dialogMessage;
    bool octvbSupportChecked = false;
    bool nvlMemCfgAllocated = false;
    bool usesNvlAdc = false;      // R8 vf_points_nvl=false (MSR 0x196); R8 intel_vf_curve preserves ADC check
    unsigned slotDispatchCount = 1; // Safe=1; Faithful vf_points_nvl=2 (double-connect quirk)
};

// R8 Deltas #1 & #2: MainWindow::on_actionOCTVB_triggered (0x90c920) + octvb5::octvb5 (0x6ab6e0)
S05LaunchDecision s05EvaluateOctvbLaunch(S05IntelGen gen, bool octvbSupported, bool isR8Build = true);

// R8 Delta #3: MainWindow::on_actionVF_Points_triggered (0x90bb50) + vf_points_nvl::vf_points_nvl (0xa207c0)
struct OcGateStatus;
S05LaunchDecision s05EvaluateVfPointsLaunch(S05IntelGen gen, const OcGateStatus &ocGate,
                                            bool coreNonEmpty, bool ringNonEmpty,
                                            std::uint32_t ocMiscConfigData,
                                            bool ecPresent, bool isVzedcBoard,
                                            bool isR8Build = true,
                                            S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite);

// MainWindow::on_actionVF_Curve_triggered (0x90d9c0) + R8 intel_vf_curve ADC contrast (0x8f6680)
S05LaunchDecision s05EvaluateVfCurveLaunch(bool isAmd, S05IntelGen gen, const OcGateStatus &ocGate,
                                           std::uint32_t ocMiscConfigData,
                                           bool ecPresent, bool isVzedcBoard,
                                           S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite);

// Guard for dead vf_points_nvl::populate_vf_points (0xa1bd80) null-deref hazard (#18)
int s05PopulateVfPointsNvlGuard(bool hasValidTableWidgets,
                                S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite);

// Audit guard for octvb4/octvb5 dead scrollBar paintEvent geometry drift (#8)
struct S05ScrollBarAudit {
    bool usesSafeScrollArea = true;
    bool scrollBarIsNullInElf = true;
    bool mutatesChildGeometryInPaint = false;
};
S05ScrollBarAudit s05AuditOctvbScrollSafety(S05ExecutionMode mode);

// ---------------------------------------------------------------------------
// 4. OCTVB Engine (octvb / octvb3 / octvb4 / octvb5 / OCTVB_ARL / OCTVB_NVL)
// ---------------------------------------------------------------------------
struct OctvbEntry {
    int index = 0;     // 1..10 active cores (Legacy/ADL), 0..9 (ARL TRL), 0..7 (NVL TRL), or core/cluster ID
    int ratio = 0;     // Reference turbo ratio (from MSR 0x1AD / per-core)
    int tempA = 0;     // degC
    int binsA = 0;     // ratio offset bins
    int tempB = 0;     // degC
    int binsB = 0;     // ratio offset bins (omitted on CML octvb)
    bool isAtomCluster = false;
    int computeUnit = 0; // 0 = CU0, 1 = CU1 (NVL only)
};

struct OctvbBoostRequest {
    enum class Kind { Plus1, Plus2, UntilMhz };
    Kind kind = Kind::Plus1;
    double bclkMhz = 100.0;
    double targetMhz = 0.0;      // Used when kind == UntilMhz
    bool isRpl = false;          // +30.0 thermal curve offset on RPL (octvb3)
    int computeUnit = 0;         // NVL CU selector
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
};

struct OctvbBoostPlan {
    int error = 0;               // 0, -EINVAL (empty target), -EALREADY ("No Need!"), -ENOTSUP
    std::string dialogTitle;     // "", "Error", "Info", "Settings"
    std::string dialogMessage;   // "", "No Target!", "No Need!", "Applied"
    double normalizedBclkMhz = 100.0;
    std::vector<int> newTrlRatios;
    std::vector<int> newPerCoreRatios;
    std::vector<OctvbEntry> entries;
};

OctvbBoostPlan s05ComputeOctvbBoost(S05IntelGen gen,
                                    const std::vector<int> &currentTrlRatios,
                                    const std::vector<int> &currentPerCoreRatios,
                                    const std::vector<double> &granularMinusCents,
                                    const OctvbBoostRequest &req);

int s05ReadOctvb(R8LowLevelBus &bus, S05IntelGen gen, int selectorIdx, int computeUnit,
                 const std::vector<std::uint32_t> &nvlCoreIds,
                 std::vector<OctvbEntry> &out, const OcmbLimits &limits = OcmbLimits());

int s05WriteOctvb(R8LowLevelBus &bus, S05IntelGen gen, int selectorIdx, int computeUnit,
                  const std::vector<std::uint32_t> &nvlCoreIds,
                  const std::vector<OctvbEntry> &entries,
                  S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite,
                  const OcmbLimits &limits = OcmbLimits());

// OCTVB_ARL::set_trl2 / set_percore2 scalar tempB clamp helper (Hazard #10: 100 vs 105)
int s05WriteOctvbArlGlobal2(R8LowLevelBus &bus, bool isTrl,
                            const std::vector<std::uint32_t> &ids,
                            int globalTempA, int globalTempB,
                            const std::vector<int> &binsA,
                            const std::vector<int> &binsB,
                            S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite,
                            const OcmbLimits &limits = OcmbLimits());

// ---------------------------------------------------------------------------
// 5. VF Points, Target DieSense & Proposed VF Points Engine
// ---------------------------------------------------------------------------
struct VfPointEntry {
    int pointIndex = 0;      // 1..15 (Legacy/ARL) or 0..15 (NVL)
    int ratio = 0;
    int offsetMv = 0;
    std::uint32_t rawLo32 = 0;
};

struct OcGateStatus {
    bool ocLock = false;
    bool ocEnable = false;
    bool ocOptIn = true;     // Hardcoded true in ELF get_oc_ok() (0x2578d6)
    bool ok = false;         // !ocLock && ocEnable (Safe also checks ocOptIn)
    std::string warningText; // Concat of "OC Lock! ", "OC Dis! ", "OC OptIn Dis! "
    // Additive R16 server/HEDT OC capability fields:
    std::string ocEnableSource = "capid0b"; // "capid0b" | "ocmb_0x01" | "msr_194_bins"
    std::uint32_t ocmbCapsRaw = 0u;         // Raw lo32 from OCMB 0x80000001 (GET_OC_CAPABILITIES)
    std::uint8_t ocBins = 0u;               // MSR 0x194 bits [19:17] (7 == unlimited)
    bool capid0bValid = true;               // false on server/HEDT hosts lacking client 00:00.0+0xE8
};

struct VfPointsReadDiag {
    std::uint8_t stopOcmbStatus = 0u;
    int stopPointIndex = -1;
    bool vfCurveSupported = true;
    bool hasDomainTargetFallback = false;
    int domainTargetRatio = 0;
    bool domainTargetOverrideMode = false;
    int domainTargetVoltMv = 0;
    std::uint32_t domainTargetRawLo32 = 0u;
};

const char *s05OcmbStatusName(std::uint8_t status);

OcGateStatus s05ReadOcGate(R8LowLevelBus &bus, std::uint32_t capid0B,
                           S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite);

OcGateStatus s05ReadOcGateAuto(R8LowLevelBus &bus,
                               bool hasExplicitCapid0B,
                               std::uint32_t explicitCapid0B,
                               S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite,
                               const OcmbLimits &limits = OcmbLimits(),
                               std::uint32_t *capid0BUsedOut = nullptr,
                               int *pciReadErrorOut = nullptr);

int s05ReadVfPoints(R8LowLevelBus &bus, S05IntelGen gen, int domain, int coreOrTile,
                    bool perCore, const std::vector<std::uint32_t> &nvlCoreIds,
                    std::vector<VfPointEntry> &out,
                    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite,
                    const OcmbLimits &limits = OcmbLimits(),
                    VfPointsReadDiag *diag = nullptr);

int s05WriteVfPointOffset(R8LowLevelBus &bus, S05IntelGen gen, int domain, int coreOrTile,
                          bool perCore, int uiRowIndex, int offsetMv,
                          const std::vector<std::uint32_t> &nvlCoreIds,
                          S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite,
                          const OcmbLimits &limits = OcmbLimits());

// Explicit Wr_VFPoint_offset_ring (0x3823c0) entry exposing Hazard #16 (NVL domain 2 drop)
int s05WriteVfPointOffsetRingLegacy(R8LowLevelBus &bus, S05IntelGen gen,
                                    int uiRowIndex, int offsetMv,
                                    std::uint32_t nvlCid0,
                                    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite,
                                    const OcmbLimits &limits = OcmbLimits());

// Live vf_update() helper for vf_points_arl / vf_points_nvl (R8 NVL always uses MSR 0x196)
int s05ReadVfUpdateTelemetry(R8LowLevelBus &bus, S05IntelGen gen, unsigned cpu,
                             bool nvlAdcEnabled, int nvlAdcMv,
                             double &freqMhzOut, int &voltMvOut, bool &usedMsr196Out);

// target_diesense rd_ll() jump-table lookup (0x1688990 / 0x16889b4): 1..8 -> mOhm, else false
bool s05LookupLlcLoadlineMohm(int llcLevel, double &mohmOut);

// Exact target_diesense::C2 default regression parameters (0x9dbbfc..0x9dc2e0):
// - get_load_current (0x9db1c0): (w[0] + sum(feats[i] * w[i+1])) * 187.0 / 210.0 (< 35.0 -> 25.0)
// - get_cooler (0x9db280): 8x12 .rodata table lookup by powerW + 5.0 bias
struct DieSenseModelParams {
    double numPcores = 8.0;            // target_diesense+0xf8 default 8.0
    double numEcores = 16.0;           // target_diesense+0xf0 default 16.0
    double htEnabled = 1.0;            // target_diesense+0x100 default 1.0
    double ecoreFreqMhz = 4300.0;      // target_diesense+0x118 default 4300.0 (0 when numEcores <= 0)
    double coolerScore = 125.0;        // target_diesense+0x108 default 125.0
    bool computeCoolerFromTable = false;
    double coolerPowerW = 250.0;       // powerW argument for target_diesense::get_cooler
    double coolerTempC = 80.0;         // feats[2] temperature argument for get_cooler
    double coolerAuxFeat3 = 0.0;       // feats[3] argument for get_cooler (row 6 weights are 0.0)
    std::vector<double> loadCurrentWeights; // Empty => ELF 7-weight .rodata table (0x1688a10 + -0.15)
    std::vector<double> baseVidsMv;         // Optional per-row base VID (mV), indexed like currentPoints
    std::vector<std::pair<double, double>> fusedVfCurve; // Optional (freqMhz, vidMv) anchors (0x9dcb22)
    std::vector<int> trlRatios;             // Optional MSR 0x1AD TRL ratios for per-VF-point activePcores lookup
    bool enforceMonotonicity = true;        // Downward & upward neighbor VID monotonicity clamp
    double targetFreqMhz = 0.0;             // Optional (>0) between-VF-point target frequency for inverse interpolation
};

// Exact ELF target_diesense::get_load_current (0x9db1c0):
//   sum = weights[0] + sum(features[i] * weights[i + 1])
//   currentA = (sum * 187.0) / 210.0; if (currentA < 35.0) currentA = 25.0;
// Empty weights uses the verified 7-element ELF .rodata vector.
double s05ComputeDieSenseLoadCurrentA(
    const std::vector<double> &features,
    const std::vector<double> &weights = std::vector<double>());

// Exact ELF target_diesense::get_cooler (0x9db280):
//   Selects first bucket col in [0..11] where powerW >= lowerBound[col] (else 0),
//   evaluates intercept[col] + sum_{k=0..4}(features[k] * weight[k][col]) + 5.0.
double s05ComputeDieSenseCoolerScore(
    const std::vector<double> &features,
    double powerW);

struct DieSenseProposalRow {
    int pointIndex = 0;
    int ratio = 0;
    double loadCurrentA = 0.0;
    int targetDieSenseMv = 0;
    int proposedOffsetMv = 0;
};

int s05ComputeDieSenseProposal(const std::vector<VfPointEntry> &currentPoints,
                               int llcLevel, double acLlMohm, double dcLlMohm,
                               int selectedRow, int targetDieSenseMv,
                               std::vector<DieSenseProposalRow> &out,
                               const DieSenseModelParams *model = nullptr);

// Read-only proposed_vfpt table formatter
std::string s05FormatProposedVfTable(const std::vector<DieSenseProposalRow> &rows);

// ---------------------------------------------------------------------------
// 6. Intel VF Curve Sweep & Live Trace State Machine (Deterministic / Cancelable)
// ---------------------------------------------------------------------------
struct VfCurveSample {
    int coreIndex = 0;       // -1 for domain-wide (Big/Ring/Atom)
    int ratio = 0;
    int freqMhz = 0;
    int voltMv = 0;
};

struct VfCurveSweepConfig {
    S05IntelGen gen = S05IntelGen::AdlRplRkl;
    bool perCoreMode = false;
    bool includeRing = true;
    bool includeAtom = false;
    bool useNvlAdc = false;
    double bclkMhz = 100.0;
    std::vector<int> sweepRatios;
    std::vector<int> coreIds;
    unsigned atomSampleCpu = 0u;            // Representative E-core logical CPU (falls back to ecoreCpus[0] if 0)
    std::vector<unsigned> pcoreCpus;        // Optional active P-core logical CPUs (enables non-target 0x22 parking)
    std::vector<unsigned> ecoreCpus;        // Optional E-core logical CPUs (Atom sweep + E-core clamp)
    std::vector<std::uint32_t> nvlCoreIds;  // Optional NVL physical core IDs (cid << 13) for OCMB 0x1c/0x1d routing
    std::vector<double> granularMinusCents; // Optional per-core granular minus (cents) for 0x198 zero-freq fallback
    int computeUnit = 0;                    // NVL compute unit (0 or 1)
    int numComputeUnits = 1;                // NVL compute unit count (1 or 2)
    unsigned ringCpuCu0 = 0u;               // Representative CPU for NVL CU0 UFS MSR 0x620
    unsigned ringCpuCu1 = 1u;               // Representative CPU for NVL CU1 UFS MSR 0x620
    std::function<int(unsigned, int &)> nvlAdcReader; // Optional NVL_ADC_READER::get_percore_voltage(cpu, mvOut)
    S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite;
    OcmbLimits limits;
};

struct VfCurveSweepResult {
    int error = 0;           // 0, -ECANCELED, -EACCES (OC locked), -ETIMEDOUT
    bool turboLimitsRestored = false;
    unsigned nvlTurboGetCallsInFinish = 0;
    unsigned nvlTurboSetCallsInFinish = 0;
    std::vector<VfCurveSample> bigSamples;
    std::vector<VfCurveSample> ringSamples;
    std::vector<VfCurveSample> atomSamples;
    std::vector<VfCurveSample> perCoreSamples;
    std::string csvFilename; // "VF_Curve.csv" or "PC_VF_Curve.csv" (empty in ARL FaithfulReplay!)
    std::string csvContent;
    std::string formattedText;
};

// Paired sort (Safe) vs decoupled bubble sort (Faithful intel_vf_curve::sortit 0x8e8870)
void s05SortVfCurveSamples(std::vector<VfCurveSample> &samples, S05ExecutionMode mode);

// alignit_freq<int> (0x8e90a0) formatter
std::string s05AlignFreq(int freq);

// Deterministic single-step/batch sweep runner (no raw threads inside core;
// Qt GUI adapter runs this in a worker thread with shared atomic cancel flag).
VfCurveSweepResult s05RunVfCurveSweep(R8LowLevelBus &bus,
                                      const VfCurveSweepConfig &cfg,
                                      const std::atomic<bool> *cancelled = nullptr);

// Single live VF trace tick (replaces blocking 1s UI-thread sleep in update_vf_trace).
int s05PollVfTraceSample(R8LowLevelBus &bus, S05IntelGen gen, unsigned cpu,
                         double bclkMhz, VfCurveSample &out);

// Non-blocking cancelable VF trace session manager (replaces update_vf_trace + ~intel_vf_curve leaks)
class S05VfTraceSession {
public:
    S05VfTraceSession(S05IntelGen gen, unsigned cpu, double bclkMhz,
                      S05ExecutionMode mode = S05ExecutionMode::SafeHardwareWrite);
    ~S05VfTraceSession();

    S05VfTraceSession(const S05VfTraceSession &) = delete;
    S05VfTraceSession &operator=(const S05VfTraceSession &) = delete;

    void setCanStart(bool ready);
    void requestStop();
    bool stopRequested() const;
    bool isRunning() const;

    // In SafeHardwareWrite, returns -EAGAIN immediately if !canStart (0 us UI sleep).
    // In FaithfulElfReplay, reproduces update_vf_trace's delayUs(1000000) stall.
    int step(R8LowLevelBus &bus, VfCurveSample &out);
    void shutdown();

private:
    S05IntelGen gen_;
    unsigned cpu_;
    double bclkMhz_;
    S05ExecutionMode mode_;
    std::atomic<bool> canStart_;
    std::atomic<bool> stopRequested_;
    bool running_;
};

// ---------------------------------------------------------------------------
// 7. Modular Board Panel Registry Export (1-Line Integrator Hookup in board_panel.cpp)
// ---------------------------------------------------------------------------
PanelActionTable r84S05Actions();

} }
