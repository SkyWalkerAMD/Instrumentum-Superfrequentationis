// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel.h"
#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace octool { namespace core {

// Modular capture-registry hook for board_panel_registry.h (16 actions covering
// all 20 R8.4-S04b classes across Groups D, E, and F). Returned by value to
// match board_panel.cpp::findR8PanelAction (`PanelActionTable (*)()`).
PanelActionTable r84S04bActions();

namespace r84_s04b {

// ============================================================================
// 0. Execution Policy, Status, Hardware Constants, Seams & OCMB Mailbox
// ============================================================================

enum class ExecutionMode {
    SafeHardwareWrite, // Default: bounded polls, safety clamps, bug fixes (Q01/02/04/08/09/11/12/14/15/16/20)
    FaithfulElfReplay  // Opt-in: replays legacy Linux R8 ELF quirks for golden-trace verification
};

struct ActionStatus {
    int error = 0;                // 0 or negative errno (-EINVAL, -ERANGE, -ENODEV, -EIO, -ETIMEDOUT, -ENOTSUP)
    int resumeError = 0;          // Non-zero if arbitration resume failed
    bool dialogShown = false;
    std::string dialogTitle;
    std::string dialogBody;
    bool fatalExitRequested = false; // Witness for Q01 exit(0) in FaithfulElfReplay (never terminates process)
    int fatalExitCode = 0;
    std::vector<std::string> quirksTriggered;
    std::vector<std::string> opsLog;

    void addQuirk(const char *tag) {
        if (!tag) return;
        for (std::size_t i = 0; i < quirksTriggered.size(); ++i) {
            if (quirksTriggered[i] == tag) return;
        }
        quirksTriggered.push_back(tag);
    }
};

struct S04bClassMeta {
    const char *name;
    const char *group; // "D", "E", "F"
    bool editable;
    bool modifiedInR8;
    const char *summary;
};

// Authoritative inventory of all 20 Qt5 classes owned by R8.4-S04b.
const std::vector<S04bClassMeta> &s04bClassCatalog();

// Shared hardware register & formula constants (verified against R8 Linux ELF).
constexpr std::uint32_t kMsrSpecCtrl          = 0x00000048u;
constexpr std::uint32_t kMsrGnrBias0x6d       = 0x0000006du;
constexpr std::uint32_t kMsrUcodeRev          = 0x0000008bu;
constexpr std::uint32_t kMsrInvalidateLlc     = 0x00000098u;
constexpr std::uint32_t kMsrGnrBias0xcd       = 0x000000cdu;
constexpr std::uint32_t kMsrInvalidateL1      = 0x0000010bu;
constexpr std::uint32_t kMsrOcMailbox         = 0x00000150u;
constexpr std::uint32_t kMsrCorePllRatioVolt  = 0x00000196u; // R8 NEW: Rd_Core_Pll_Ratio_Voltage_New
constexpr std::uint32_t kMsrPerfStatus        = 0x00000198u;
constexpr std::uint32_t kMsrPerfCtl           = 0x00000199u;
constexpr std::uint32_t kMsrClockModulation   = 0x0000019au;
constexpr std::uint32_t kMsrThermStatus       = 0x0000019cu;
constexpr std::uint32_t kMsrPrefetchCtrl      = 0x000001a4u;
constexpr std::uint32_t kMsrGnrBias0x1a9      = 0x000001a9u;
constexpr std::uint32_t kMsrTurboRatioLimit   = 0x000001adu;
constexpr std::uint32_t kMsrTurboRatioLimit1  = 0x000001aeu;
constexpr std::uint32_t kMsrPerfMetrics       = 0x00000329u;
constexpr std::uint32_t kMsrPerfCapabilities  = 0x00000345u;
constexpr std::uint32_t kMsrFixedCtrCtrl      = 0x0000038du;
constexpr std::uint32_t kMsrPerfGlobalCtrl    = 0x0000038fu;
constexpr std::uint32_t kMsrPebsEnable        = 0x000003f1u;
constexpr std::uint32_t kMsrPebsDataCfg       = 0x000003f2u;
constexpr std::uint32_t kMsrRaplPowerUnit     = 0x00000606u;
constexpr std::uint32_t kMsrPkgPowerLimit     = 0x00000610u;
constexpr std::uint32_t kMsrPkgEnergyStatus   = 0x00000611u;
constexpr std::uint32_t kMsrUncoreRatioLimit  = 0x00000620u;
constexpr std::uint32_t kMsrCorePerfLimit     = 0x0000064fu;
constexpr std::uint32_t kMsrAtomTurboLimit    = 0x00000650u;
constexpr std::uint32_t kMsrRingPerfLimit     = 0x000006b1u;
constexpr std::uint32_t kMsrHwpEnable         = 0x00000770u;
constexpr std::uint32_t kMsrHwpRequest        = 0x00000774u;
constexpr std::uint32_t kMsrAtomLlcTunerBase  = 0x00001320u; // 0x1320..0x1327

constexpr std::uint16_t kVrmRegVcoreMv        = 0x0021u;
constexpr std::uint16_t kVrmRegAuxMv          = 0x0022u;
constexpr std::uint8_t  kEcSmbus1p8Addr       = 0x22u;
constexpr std::uint8_t  kEcSmbus1p8Cmd        = 0x01u;
constexpr int           kEcSmbus1p8BaseMv     = 1800; // 0x708
constexpr int           kEcSmbus1p8StepMv     = 10;

constexpr unsigned      kDefaultOcmbMaxPolls  = 200u; // Matches intel_pm3::pm2_done 0xc8
constexpr double        kOcmbVidScale         = 0.9766129;
constexpr double        kNvlPllFreqStepMhz    = 16.67;
constexpr double        kNvlPllVidStepMv      = 2.5;

constexpr std::uint32_t kCtlResultSuccess         = 0x00000000u;
constexpr std::uint32_t kCtlResultGenericUnknown  = 0x40000001u;
constexpr std::uint32_t kCtlResultErrorLoad       = 0x40000026u;

struct CoreDescriptor {
    unsigned cpuIndex = 0;
    std::uint32_t physId = 0;
    bool isPCore = true;      // type == 1 (P-core) vs type == 0 (E-core)
    unsigned ccd = 0;         // 0 or 1
    std::uint8_t fusedRatio = 50u;
    double fusedVidMv = 1100.0;
    bool useLiveBclk = false; // My_Processor_Cores::vec_bool_0x120[core]
};

struct OcmbResult {
    int error = 0;
    std::uint8_t statusByte = 0;
    std::uint32_t data = 0;
    unsigned polls = 0;
    bool unboundedSpinWitnessed = false;
};

// Bounded MSR 0x150 OC Mailbox helper built directly on R8LowLevelBus.
class OcmbMailbox {
public:
    explicit OcmbMailbox(R8LowLevelBus &bus,
                         unsigned maxPolls = kDefaultOcmbMaxPolls,
                         std::uint32_t pollDelayUs = 0);

    OcmbResult transact(unsigned cpu, std::uint32_t cmdEdx, std::uint32_t dataEax,
                        bool waitCompletion = true, bool trailingRead = false,
                        ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                        bool legacyWasUnbounded = false);

    OcmbResult transactNvlCore(unsigned cpu, std::uint32_t physId,
                               std::uint32_t baseCmdEdx, std::uint32_t dataEax,
                               bool waitCompletion = true,
                               ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                               bool legacyWasUnbounded = false);

    unsigned maxPolls() const { return maxPolls_; }

private:
    R8LowLevelBus &bus_;
    unsigned maxPolls_;
    std::uint32_t pollDelayUs_;
};

// Intel IGCL GPU OC seam (for arc_oc; mockable on Linux without exit(0)).
struct IgclOcProps {
    bool supported = false;
    double freqOffsetMin = 0.0;
    double freqOffsetMax = 0.0;
    double freqOffsetStep = 0.0;
    double voltOffsetMin = 0.0;
    double voltOffsetMax = 0.0;
    double powerMin = 0.0;
    double powerMax = 0.0;
    double tempMin = 0.0;
    double tempMax = 0.0;
};

struct IgclOcState {
    double freqOffsetMhz = 0.0;
    double voltOffsetV = 0.0;
    double lockFreqMhz = 0.0;
    double lockVoltV = 0.0;
    double lockVoltMvScaled = 0.0;  // lockVoltV * 1000.0
    double powerLimitW = 0.0;
    double powerLimitMwScaled = 0.0; // powerLimitW * 1000.0
    double tempLimitC = 0.0;
};

class IgclAdapter {
public:
    virtual ~IgclAdapter() = default;
    virtual std::uint32_t init() = 0; // Linux stub returns 0x40000026
    virtual std::uint32_t enumerateAndWaive(std::uint32_t &adapterCount) = 0;
    virtual std::uint32_t getProperties(IgclOcProps &out) = 0;
    virtual std::uint32_t getState(IgclOcState &out) = 0;
    virtual std::uint32_t applyState(const IgclOcState &in, bool useLock) = 0;
    virtual void close() = 0;
};

// Faithfully models the Linux R8 ELF IGCL stubs (ctlInit -> 0x40000026,
// all other ctl* -> 0x40000001).
class LinuxStubIgclAdapter final : public IgclAdapter {
public:
    std::uint32_t init() override { return kCtlResultErrorLoad; }
    std::uint32_t enumerateAndWaive(std::uint32_t &adapterCount) override {
        adapterCount = 0u;
        return kCtlResultGenericUnknown;
    }
    std::uint32_t getProperties(IgclOcProps &out) override {
        out = IgclOcProps();
        return kCtlResultGenericUnknown;
    }
    std::uint32_t getState(IgclOcState &out) override {
        out = IgclOcState();
        return kCtlResultGenericUnknown;
    }
    std::uint32_t applyState(const IgclOcState &, bool) override {
        return kCtlResultGenericUnknown;
    }
    void close() override { closed_ = true; }
    bool closed() const { return closed_; }

private:
    bool closed_ = false;
};

// Profile / report storage seam (.sav XOC profiles, report.txt).
class ProfileStore {
public:
    virtual ~ProfileStore() = default;
    virtual int readBytes(const std::string &path, std::vector<std::uint8_t> &out) = 0;
    virtual int writeBytes(const std::string &path, const std::vector<std::uint8_t> &data) = 0;
};

// Platform / process / window discovery seam (replaces find_window_from_name / keyf7).
class PlatformEnv {
public:
    virtual ~PlatformEnv() = default;
    virtual std::string motherboardName() const = 0;
    virtual std::string cpuBrandString() const = 0;
    virtual bool isProcessRunning(const std::string &name) const = 0;
    virtual bool findWindowByName(const std::string &name) const = 0;
    virtual int sendHotkeyF7() = 0; // returns -ENOTSUP on Linux
};

// Platform memory/UFS/ADC/report seam decoupling S04b from S04a concrete classes.
class PlatformMemCfgSeam {
public:
    virtual ~PlatformMemCfgSeam() = default;
    virtual int setUfsMinMaxRatio(unsigned ccd, std::uint8_t minRatio, std::uint8_t maxRatio) = 0;
    virtual int setOcTurboRatioLimits(bool isECore, unsigned ccd,
                                      const std::vector<std::uint8_t> &ratios) = 0;
    virtual int maxOutAllLimits() = 0;
    virtual int readPm1Telemetry(std::vector<double> &valuesOut) = 0;
    virtual int readNvlAdcRailMv(unsigned railIndex, double &mvOut) = 0;
    virtual int readNvlAdcVftMv(std::vector<double> &perCoreMvOut) = 0;
    virtual int printGnrReportSections(
        std::vector<std::pair<std::string, std::string>> &sectionsOut) = 0;
    virtual bool ccdRepresentativePhysId(unsigned ccd, std::uint32_t &physIdOut) const {
        (void)ccd;
        physIdOut = 0u;
        return false;
    }
};

// Shared pure helper codecs & MSR helpers.
std::uint32_t encodeOcmbVid(int mv);
int decodeOcmbVid(std::uint32_t rawVid);
int encodeEcSmbus1p8V(int mv, std::uint8_t &encodedOut,
                      ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
int decodeEcSmbus1p8V(std::uint8_t raw);
double granularStepSizeFromCode(std::uint32_t code);
std::uint64_t fillEightBytes(std::uint8_t value);

// Shared CCD tile routing, MSR 0x620 RMW, and NVL OCMB 0x8000002b helpers.
unsigned representativeCpuForCcd(const std::vector<CoreDescriptor> &cores, unsigned ccd);
std::uint32_t representativePhysIdForCcd(const std::vector<CoreDescriptor> &cores, unsigned ccd);
int writeUfsMinMaxRatioMsr(R8LowLevelBus &bus, unsigned cpu,
                           std::uint8_t minRatio, std::uint8_t maxRatio);
int writeNvlOcTurboRatioLimitsOcmb(R8LowLevelBus &bus, bool isECore, unsigned ccd,
                                   const std::vector<std::uint8_t> &ratios,
                                   ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                                   unsigned maxPolls = kDefaultOcmbMaxPolls);

// R8 NEW: Rd_Core_Pll_Ratio_Voltage_New (0x38fac0) reading MSR 0x196.
int rdCorePllRatioVoltageNew(R8LowLevelBus &bus, unsigned cpu,
                             double &freqMhzOut, int &vidMvOut);

// set_granular_frequency_minus (0x38cf80): OCMB 0x80000026 -> 0x80000027.
ActionStatus setGranularFrequencyMinus(R8LowLevelBus &bus, unsigned cpu,
                                       bool isNvl, std::uint32_t physId,
                                       double deltaMhz,
                                       ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                                       unsigned maxPolls = kDefaultOcmbMaxPolls,
                                       std::uint8_t *writtenStepsOut = nullptr);

// Reads current granular minus delta (MHz) from OCMB 0x80000026.
int readGranularFrequencyMinus(R8LowLevelBus &bus, unsigned cpu,
                               bool isNvl, std::uint32_t physId,
                               double &deltaMhzOut,
                               ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                               unsigned maxPolls = kDefaultOcmbMaxPolls);

// MainWindow dispatch audit for all 8 S04b entry actions.
struct S04bLaunchContext {
    bool isAmd = false;
    bool isNvl = false;
    bool isGnrSp = false;
    bool isArl = false;
};

struct S04bLaunchDecision {
    int error = 0;
    bool allowed = false;
    bool hiddenTier2 = false;
    std::string targetPanel;
    std::string warningTitle;
    std::string warningBody;
};

S04bLaunchDecision evaluateS04bMainWindowLaunch(const S04bLaunchContext &ctx,
                                                const std::string &actionName,
                                                R8LowLevelBus *bus = nullptr,
                                                ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                                                unsigned maxPolls = kDefaultOcmbMaxPolls);

// ============================================================================
// 1. Group D -- Extreme-OC (XOC) Dialogs (4 Classes)
//    adl_xoc, arl_xoc, gnr_xoc, nvl_xoc
// ============================================================================

// --- 1.1 adl_xoc (C1@0x6cc9e0, sizeof=0x1058) ---
struct AdlXocVoltages {
    int vcoreMv = 0;
    int vrm2940Mv = 0;
    int ivrSaMv = 0;
    int ivrL2Mv = 0;
    bool applyVcore = false;
    bool applyVrm2940 = false;
    bool applyIvrSa = false;
    bool applyIvrL2 = false;
};

struct AdlXocProfile {
    int vcoreMv = 0;
    int vrm2940Mv = 0;
    int ivrSaMv = 0;
    int ivrL2Mv = 0;
    int pRatio = 0;
    int eRatio = 0;
    int ringRatio = 0;
};

class AdlXocController {
public:
    static constexpr int kPatchMinExclusiveMv = 1250;
    static constexpr int kPatchMaxInclusiveMv = 2049;
    static constexpr int kPatchVoltageMv      = 2050; // 0x802
    static constexpr std::uint32_t kPatchDelayUs = 100000u; // 100 ms

    void setXocRiskyChecked(bool checked) { xocRiskyChecked_ = checked; }
    bool xocRiskyChecked() const { return xocRiskyChecked_; }
    bool patchActive() const { return patchActive_; }
    int savedPatchVcoreMv() const { return savedPatchVcoreMv_; }
    const AdlXocProfile &state() const { return state_; }
    void setState(const AdlXocProfile &s) { state_ = s; }

    ActionStatus patchitIn(R8LowLevelBus &bus, R8VrmController &vrm6926, int core0TempC);
    ActionStatus patchitOut(R8LowLevelBus &bus, R8VrmController &vrm6926);

    ActionStatus stepBigCoreRatio(R8LowLevelBus &bus, R8VrmController &vrm6926,
                                  int delta, int core0TempC,
                                  ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus stepSmallCoreRatio(R8LowLevelBus &bus, int delta);
    ActionStatus stepRingRatio(R8LowLevelBus &bus, int delta,
                               ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus applyVoltages(R8LowLevelBus &bus, R8VrmController &vrm6926,
                               R8VrmController &vrm2940, const AdlXocVoltages &v,
                               ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus saveProfile(ProfileStore &store, const std::string &path) const;
    ActionStatus loadProfile(ProfileStore &store, const std::string &path,
                             R8LowLevelBus *bus = nullptr,
                             R8VrmController *vrm6926 = nullptr,
                             R8VrmController *vrm2940 = nullptr,
                             ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                             const std::vector<CoreDescriptor> *cores = nullptr,
                             int core0TempC = 25);

private:
    bool xocRiskyChecked_ = false;
    bool patchActive_ = false;
    int savedPatchVcoreMv_ = 0;
    AdlXocProfile state_;
};

// --- 1.2 arl_xoc (C1@0x51efc0, sizeof=0x300) ---
struct ArlXocVoltageInputs {
    std::string vcoreIn;  // lineEdit   [ui+0x90]
    std::string pcoreV;   // lineEdit_2 [ui+0x50]
    std::string ecoreV;   // lineEdit_3 [ui+0x28]
    std::string v1p8Cpu;  // lineEdit_4 [ui+0x58] (EC-SMBus 0x22:1)
    std::string ringV;    // lineEdit_5 [ui+0xe8]
};

struct ArlXocProfile {
    int vcoreMv = 0;
    int pcoreMv = 0;
    int ecoreMv = 0;
    int ringMv = 0;
    int ec1p8Mv = 1800;
    double pRatio = 0.0;
    double eRatio = 0.0;
    int ringRatio = 0;
};

class ArlXocController {
public:
    static constexpr std::uint16_t kArlVrmId = 0x078au;
    static constexpr int kMaxVoltageLimitMv  = 1620; // 0x654
    static constexpr std::uint32_t kRingFallbackTemplate = 0x00020300u;

    ActionStatus init(R8LowLevelBus &bus, R8VrmController &vrmParent,
                      ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus stepBigCoreRatio(R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
                                  int stepSign,
                                  ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus stepSmallCoreRatio(R8LowLevelBus &bus, int delta);
    ActionStatus stepRingRatio(R8LowLevelBus &bus, int delta,
                               ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    // PB9: SafeHardwareWrite fixes Q04 (reads ecoreV and writes E-cores);
    // FaithfulElfReplay replays Q04 (reads pcoreV and writes P-cores twice).
    ActionStatus applyVoltages(R8LowLevelBus &bus, R8VrmController &vrmParent,
                               R8SmbusI2cTransport &ecSmbus,
                               const std::vector<CoreDescriptor> &cores,
                               const ArlXocVoltageInputs &in,
                               ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    ActionStatus saveProfile(ProfileStore &store, const std::string &path) const;
    ActionStatus loadProfile(ProfileStore &store, const std::string &path);
    ActionStatus loadProfile(ProfileStore &store, const std::string &path,
                             R8LowLevelBus &bus, R8VrmController &vrmParent,
                             R8SmbusI2cTransport &ecSmbus,
                             const std::vector<CoreDescriptor> &cores,
                             ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    const ArlXocProfile &state() const { return state_; }
    void setState(const ArlXocProfile &s) { state_ = s; }
    double granularStepMhz() const { return granularStepMhz_; }

private:
    ArlXocProfile state_;
    double granularStepMhz_ = 16.67;
    bool initialized_ = false;
};

// --- 1.3 gnr_xoc (C1@0x583420, sizeof=0xf8) ---
struct GnrXocR23Config {
    double optimismScale = 100.0;         // lineEdit_3 ("100")
    int maxVoltageMv = 1200;              // lineEdit_4 ("1200")
    int maxFreqMhz = 5500;                // lineEdit_6 ("5500")
    int minFreqMhz = 5400;                // lineEdit_7 ("5400")
    double lowCurveThresholdMhz = 5500.0;
    double midCurveThresholdMhz = 5800.0; // SafeHardwareWrite makes 3rd curve reachable > midCurveThresholdMhz (Q08)
};

struct GnrXocManualVoltages {
    int vcoreMv = 0;
    int perCoreMv = 0;
    int ringMv = 0;
    bool applyVcore = false;
    bool applyPerCore = false;
    bool applyRing = false;
};

struct GnrXocR23CoreSelection {
    unsigned cpuIndex = 0;
    int selectedRatio = 0;
    double predictedVoltageMv = 0.0;
    int curveBranchUsed = 0; // 1 = low, 2 = mid (+20), 3 = blended (-30)
};

struct GnrXocR23Result {
    ActionStatus status;
    std::vector<GnrXocR23CoreSelection> selections;
    bool xocSetEmitted = false;
};

class GnrXocController {
public:
    static constexpr std::uint16_t kGnrVrmId   = 0x078cu;
    static constexpr int           kMaxVcoreMv = 3000; // 0xbb8

    void setXocSetCallback(std::function<void()> cb) { onXocSet_ = std::move(cb); }
    unsigned xocSetEmitCount() const { return xocSetEmitCount_; }
    const GnrXocR23Config &defaultConfig() const { return config_; }

    ActionStatus init(R8LowLevelBus &bus, R8VrmController &vrmParent,
                      ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus stepCoreRatio(R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
                               int delta,
                               ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus stepRingRatio(R8LowLevelBus &bus, PlatformMemCfgSeam &memCfg,
                               int delta, unsigned ccdCount = 1u,
                               ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus applyManualVoltages(R8LowLevelBus &bus, R8VrmController &vrmParent,
                                     const std::vector<CoreDescriptor> &cores,
                                     const GnrXocManualVoltages &v,
                                     ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    // Pure curve evaluator exposing Q08 Safe vs FaithfulElfReplay behavior.
    static double predictMinus110CR23Voltage(double freqMhz, double fusedRatio,
                                             double fusedVidMv, double optimismScale,
                                             double lowThreshMhz, double midThreshMhz,
                                             ExecutionMode mode,
                                             int &branchUsedOut, int &errorOut,
                                             bool &q08WitnessedOut);

    // PB3: "-110C R23 Predicted Config" + emits xoc_set().
    GnrXocR23Result applyMinus110CR23Config(R8LowLevelBus &bus,
                                            const std::vector<CoreDescriptor> &cores,
                                            const GnrXocR23Config &cfg,
                                            ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

private:
    GnrXocR23Config config_;
    std::function<void()> onXocSet_;
    unsigned xocSetEmitCount_ = 0;
    int coreRatio_ = 50;
    int ringRatio_ = 40;
    bool initialized_ = false;
};

// --- 1.4 nvl_xoc (C1@0x6911b0, sizeof=0x370 -- R8 CHANGED: 7 semantic diffs) ---
struct NvlXocVoltageInputs {
    std::string vcoreIn;
    std::string pcoreV;
    std::string ecoreV;
    std::string v1p8Cpu; // EC-SMBus 0x22:1
    std::string ringV;
};

struct NvlXocProfile {
    int vcoreMv = 0;
    int pcoreMv = 0;
    int ecoreMv = 0;
    int ringMv = 0;
    int ec1p8Mv = 1800;
    double pRatio = 0.0;
    double eRatio = 0.0;
    int ringRatio = 0;
};

class NvlXocController {
public:
    static constexpr int           kCheckVrmAltCode       = 0x16;
    static constexpr std::uint16_t kVrmIdAlt              = 0x0b56u; // R8 unified VRM_PARENT
    static constexpr std::uint16_t kVrmIdDefault          = 0x054cu; // R8 unified VRM_PARENT (vrm2971 removed)
    static constexpr int           kMaxVcoreMv            = 2400;    // 0x960
    static constexpr int           kMaxVoltageLimitMv     = 1620;    // 0x654
    static constexpr std::uint8_t  kOcmbStepdownStatus    = 0x12u;
    static constexpr int           kOcmbStepdownDeltaMv   = 10;
    static constexpr std::uint32_t kOverrideModeBit       = 0x00100000u; // bit 20
    static constexpr std::uint32_t kCoreFallbackTemplate  = 0x00400000u;
    static constexpr std::uint32_t kRingFallbackTemplate  = 0x00020300u;

    // R8 Diff 1: unified VRM_PARENT ID selection (no vrm2971).
    static std::uint16_t selectVrmParentId(int checkVrmCode);

    ActionStatus init(R8LowLevelBus &bus, R8VrmController &vrmParent,
                      PlatformMemCfgSeam &memCfg, int checkVrmCode,
                      ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus refresh(R8VrmController &vrmParent, int &vcoreMvOut);
    ActionStatus refresh(R8LowLevelBus &bus, R8VrmController &vrmParent,
                         R8SmbusI2cTransport &ecSmbus,
                         const std::vector<CoreDescriptor> &cores,
                         unsigned ccdCount = 2u,
                         ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    ActionStatus stepPCoreRatio(R8LowLevelBus &bus, PlatformMemCfgSeam &memCfg,
                                const std::vector<CoreDescriptor> &cores, int stepSign,
                                unsigned ccdCount = 2u,
                                ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus stepECoreRatio(R8LowLevelBus &bus, PlatformMemCfgSeam &memCfg,
                                const std::vector<CoreDescriptor> &cores, int stepSign,
                                unsigned ccdCount = 2u,
                                ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    // R8 Diff 3 & 4: PB5/PB6 update label_14 with QString::number(new_ring_ratio).
    ActionStatus stepRingRatio(R8LowLevelBus &bus, PlatformMemCfgSeam &memCfg,
                               int delta, unsigned ccdCount = 2u,
                               ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                               const std::vector<CoreDescriptor> *cores = nullptr);

    // R8 Diff 5 & 6: VCore <= 2400 mV, rd_fused_pcratio(core)+1 when ratio==0,
    // bit 20 override, status 0x12 -10 mV auto-stepdown retry, EC-SMBus 0x22:1, Ring CCD0/1.
    ActionStatus applyVoltages(R8LowLevelBus &bus, R8VrmController &vrmParent,
                               R8SmbusI2cTransport &ecSmbus,
                               const std::vector<CoreDescriptor> &cores,
                               const NvlXocVoltageInputs &in,
                               unsigned ccdCount = 2u,
                               ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    // R8 Diff 7: PB7/PB8 8-line profile.sav save & load (applying via R8 sequence).
    ActionStatus saveProfile(ProfileStore &store, const std::string &path) const;
    ActionStatus loadProfile(ProfileStore &store, const std::string &path,
                             R8LowLevelBus &bus, R8VrmController &vrmParent,
                             R8SmbusI2cTransport &ecSmbus, PlatformMemCfgSeam &memCfg,
                             const std::vector<CoreDescriptor> &cores,
                             unsigned ccdCount = 2u,
                             ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    std::uint16_t selectedVrmId() const { return selectedVrmId_; }
    const std::string &label14Text() const { return label14Text_; }
    const NvlXocProfile &state() const { return state_; }
    void setState(const NvlXocProfile &s) { state_ = s; }
    unsigned lastStepdownRetries() const { return lastStepdownRetries_; }

private:
    std::uint16_t selectedVrmId_ = kVrmIdDefault;
    std::string label14Text_;
    NvlXocProfile state_;
    double granularStepMhz_ = 16.67;
    unsigned lastStepdownRetries_ = 0;
    bool initialized_ = false;
};

// ============================================================================
// 2. Group E -- Intel Monitoring & Workers (7 Classes)
//    intel_pm0, intel_pm2 + worker/worker2, intel_pm3 + worker/worker2
// ============================================================================

struct CoreMonitorSample {
    unsigned cpuIndex = 0;
    double ratio = 0.0;
    int freqMhz = 0;
    int vidMv = 0;
    int dtsTempC = 0;
    double effFreqMhz = 0.0;
    bool usedMsr196 = false;
};

struct ClippingSummary {
    std::uint32_t thermStatusLog = 0;
    std::uint32_t corePerfLimitReasons = 0;
    std::uint32_t ringPerfLimitReasons = 0;
};

// --- 2.1 intel_pm0 (C1@0x8de610, sizeof=0x420, 1000 ms timer) ---
struct IntelPm0StaticSnapshot {
    std::uint32_t ucodeRev = 0;
    std::uint64_t fused1ad = 0;
    std::uint64_t fused650 = 0;
    std::uint64_t initialEnergyRaw = 0;
    std::uint8_t raplEnergyStatusUnits = 0u;
    double raplEnergyUnitJoules = 0.0;
    bool hasRaplEnergyUnit = false;
    bool isArl = false;
    int memssGear = 0;
    int memssQclkRatio = 0;
    bool bandgapBypass = false;
};

struct IntelPm0TickOutput {
    int error = 0;
    double effectiveBclkMhz = 100.0;
    double packagePowerW = 0.0;
    double measuredDtSec = 0.0;
    double energyUnitUsedJoules = 0.0;
    std::uint32_t energyDeltaRaw = 0u;
    std::vector<CoreMonitorSample> cores;
    ClippingSummary clipping;
    std::string formattedTable;
    int preservedScrollV = 0;
    int preservedScrollH = 0;
};

class IntelPm0Monitor {
public:
    static constexpr std::uint32_t kPollIntervalMs = 1000u; // 0x3e8

    ActionStatus init(R8LowLevelBus &bus, bool isArl,
                      IntelPm0StaticSnapshot &snapshotOut);
    IntelPm0TickOutput tick(R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
                            double rawBclkMhz, int tccTempC, double energyUnitJoules,
                            int currentScrollV, int currentScrollH,
                            ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    void stop() { timerActive_ = false; }
    bool timerActive() const { return timerActive_; }
    const IntelPm0StaticSnapshot &staticSnapshot() const { return snapshot_; }

private:
    IntelPm0StaticSnapshot snapshot_;
    std::uint64_t prevEnergyRaw_ = 0;
    bool hasPrevEnergy_ = false;
    std::uint64_t prevTimestampUs_ = 0;
    bool hasPrevTimestamp_ = false;
    bool timerActive_ = false;
};

// --- 2.2 intel_pm2 + intel_pm2_worker + intel_pm2_worker2 (GNR-SP) ---
struct Pm1DoneEvent {
    int error = 0;
    std::vector<double> telemetryValues;
};

struct PmCoreSampleBatch {
    int error = 0;
    int tccTempC = 100;
    std::vector<CoreMonitorSample> cores;
    ClippingSummary clipping;
};

class IntelPm2Worker {
public:
    Pm1DoneEvent runOnce(PlatformMemCfgSeam &memCfg);
};

class IntelPm2Worker2 {
public:
    PmCoreSampleBatch runOnce(R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
                              double bclkMhz, int tccTempC);
};

struct Pm2DoneResult {
    ActionStatus status;
    std::vector<double> telemetryLabels;
    std::vector<std::uint32_t> ocmb1cValues;
    bool workerRestarted = false;
};

class IntelPm2Monitor {
public:
    Pm2DoneResult onPm2Done(R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
                            const Pm1DoneEvent &ev,
                            ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                            unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);
    void onPm3Done(const PmCoreSampleBatch &batch);
    void close() { stopRequested_ = true; }
    bool stopRequested() const { return stopRequested_; }
    const std::vector<CoreMonitorSample> &lastCores() const { return lastCores_; }
    unsigned restretchCount() const { return restretchCount_; }

private:
    bool stopRequested_ = false;
    std::vector<double> telemetryLabels_;
    std::vector<CoreMonitorSample> lastCores_;
    unsigned restretchCount_ = 0;
};

// --- 2.3 intel_pm3 + intel_pm3_worker + intel_pm3_worker2 (NVL -- R8 CHANGED) ---
class IntelPm3Worker {
public:
    Pm1DoneEvent runOnce(PlatformMemCfgSeam &memCfg);
};

class IntelPm3Worker2 {
public:
    PmCoreSampleBatch runOnce(R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
                              double liveBclkMhz, int tccTempC,
                              PlatformMemCfgSeam *adcSeam = nullptr,
                              bool useAdc = false,
                              ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                              unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);
};

struct Pm3InitResult {
    ActionStatus status;
    std::uint16_t pllFastPathFlag = 0; // 0x0101 when MSR 0x196 probe returns freq != 0.0
    bool adcPromptShown = false;
    bool usingAdcReader = false;
};

struct Pm3DoneResult {
    ActionStatus status;
    std::vector<double> telemetryLabels;
    bool polledOcmb1cThisTick = false;
    std::vector<std::uint32_t> ocmb1cValues;
    bool workerRestarted = false;
    std::uint64_t tickIndex = 0;
};

class IntelPm3Monitor {
public:
    static constexpr std::uint64_t kOcmb1cTickModulus = 15u;
    static constexpr unsigned      kOcmb1cMaxPolls    = 200u; // 0xc8
    static constexpr std::size_t   kAdcSingleCcdIdx   = 0x1eu;
    static constexpr std::size_t   kAdcDualCcdIdx0    = 0x25u;
    static constexpr std::size_t   kAdcDualCcdIdx1    = 0x26u;

    Pm3InitResult init(R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
                       const PlatformEnv &env, bool userChoseAdc);

    Pm3DoneResult onPm2Done(R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
                            const Pm1DoneEvent &ev,
                            PlatformMemCfgSeam *adcSeam = nullptr,
                            unsigned ccdCount = 2u,
                            ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    void onPm3Done(const PmCoreSampleBatch &batch);
    void close() { stopRequested_ = true; }

    bool usesMsr196FastPath() const { return pllFastPathFlag_ == 0x0101u; }
    std::uint16_t pllFastPathFlag() const { return pllFastPathFlag_; }
    bool usingAdcReader() const { return useAdcReader_; }
    bool stopRequested() const { return stopRequested_; }
    std::uint64_t tickCount() const { return tickCount_; }
    const std::vector<CoreMonitorSample> &lastCores() const { return lastCores_; }

private:
    std::uint16_t pllFastPathFlag_ = 0;
    bool useAdcReader_ = false;
    bool stopRequested_ = false;
    std::uint64_t tickCount_ = 0;
    std::vector<CoreMonitorSample> lastCores_;
};

// ============================================================================
// 3. Group F -- Perf Bias, HGS, Perf Metrics, HEDT & Tier-2 Tools (9 Classes)
// ============================================================================

// --- 3.1 intel_perfbias (C1@0x8da670, sizeof=0x38) ---
class IntelPerfBiasTool {
public:
    static constexpr std::uint32_t kPerCoreDelayUs = 1000u;

    static int isEnabled(R8LowLevelBus &bus, unsigned cpu, bool &enabledOut);
    static ActionStatus apply(R8LowLevelBus &bus, const std::vector<unsigned> &cpus,
                              bool enable);
};

// --- 3.2 arl_perf_bias (C1@0x51ab40, sizeof=0x38) ---
enum class ArlPerfBiasPreset {
    GbBias = 0,       // "GB bias"
    R23CbBias = 1,    // "R23 CB bias"
    ThreeDMark = 2,   // "3D Mark"
    YCruncher1B = 3,  // "YCruncher 1B"
    YCruncher2_5B = 4,// "YCruncher 2.5B"
    R24CbBias = 5,    // "R24 CB bias"
    SevenZip = 6,     // "7Zip"
    Default = 7       // "Default"
};

struct MsrWriteSpec {
    std::uint32_t msr;
    std::uint64_t value;
};

class ArlPerfBiasTool {
public:
    static const char *presetLabel(ArlPerfBiasPreset preset);
    static ActionStatus apply(R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
                              ArlPerfBiasPreset preset);
};

// --- 3.3 gnr_sp_perf_bias (C1@0x57e430, sizeof=0x1a0) ---
enum class GnrSpPerfBiasPreset {
    GbBias = 0,       // "GB bias"
    CbBias = 1,       // "CB bias"
    YCruncher1B = 2,  // "Y-Cruncher 1B"
    YCruncher2_5B = 3,// "Y-Cruncher 2.5B"
    GpuPi = 4,        // "GPU Pi"
    ThreeDMark = 5,   // "3D Mark"
    SevenZip = 6,     // "7Zip" (tail-jumps to CbBias / r23_bias)
    Default = 7       // "Default"
};

class GnrSpPerfBiasTool {
public:
    static const char *presetLabel(GnrSpPerfBiasPreset preset);
    static std::vector<MsrWriteSpec> presetMsrTable(GnrSpPerfBiasPreset preset);
    static ActionStatus apply(R8LowLevelBus &bus, const std::vector<unsigned> &cpus,
                              GnrSpPerfBiasPreset preset,
                              const std::function<int()> &flushCacheCb = nullptr,
                              ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
};

// --- 3.4 intel_hgs (C1@0x8bb4e0, sizeof=0xa0) ---
struct HgsRowValue {
    std::uint8_t row = 0;
    std::uint8_t cls = 0;
    std::uint8_t perfRaw = 0;
    std::uint8_t eeRaw = 0;
    bool perfOverrideActive = false;
    bool eeOverrideActive = false;
};

struct HgsRowWrite {
    std::uint8_t row = 0;
    std::uint8_t cls = 0;
    std::uint8_t perfValue = 0;
    std::uint8_t eeValue = 0;
    bool perfNoOverride = false;
    bool eeNoOverride = false;
};

class IntelHgsTool {
public:
    static constexpr std::uint8_t kMaxRows = 12u; // CCP0..CCP11
    static constexpr std::uint8_t kMaxClasses = 4u; // 0..3

    static ActionStatus probeSupport(R8LowLevelBus &bus, int rowOrMinusOne,
                                     bool &supportedOut,
                                     ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                                     unsigned maxPolls = kDefaultOcmbMaxPolls);
    static ActionStatus readRow(R8LowLevelBus &bus, std::uint8_t row, std::uint8_t cls,
                                HgsRowValue &out,
                                ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                                unsigned maxPolls = kDefaultOcmbMaxPolls);
    static ActionStatus writeRow(R8LowLevelBus &bus, const HgsRowWrite &req,
                                 ExecutionMode mode = ExecutionMode::SafeHardwareWrite,
                                 unsigned maxPolls = kDefaultOcmbMaxPolls);
};

// --- 3.5 intel_perf_metric (C1@0x8d6290, sizeof=0x98) ---
struct PerfMetricThreadSample {
    unsigned cpuIndex = 0;
    std::array<std::uint8_t, 8> rawBytes = {{0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}};
    // Normalized 0..100% values in correct Intel SDM order (populated in SafeHardwareWrite):
    // [0]=Retiring, [1]=Bad_Speculation, [2]=Frontend_Bound, [3]=Backend_Bound,
    // [4]=Heavy_Operations, [5]=Branch_Mispredicts, [6]=Fetch_Latency, [7]=Memory_Bound
    std::array<double, 8> normalizedPct = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
};

struct PerfMetricSnapshot {
    ActionStatus status;
    std::array<std::string, 8> columnHeaders;
    std::vector<PerfMetricThreadSample> threads;
    std::array<double, 8> overallValues = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
    std::array<double, 8> minValues = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
    std::array<double, 8> maxValues = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
    unsigned sampleCount = 0;
};

class IntelPerfMetricTool {
public:
    static constexpr std::uint32_t kPollIntervalMs = 2000u; // 0x7d0

    static int isAvailable(R8LowLevelBus &bus, bool &availableOut);
    ActionStatus enableCounters(R8LowLevelBus &bus, const std::vector<unsigned> &cpus);
    ActionStatus disableCounters(R8LowLevelBus &bus, const std::vector<unsigned> &cpus);
    PerfMetricSnapshot sample(R8LowLevelBus &bus, const std::vector<unsigned> &cpus,
                              ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus clearStats(ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    unsigned sampleCount() const { return sampleCount_; }

private:
    unsigned sampleCount_ = 0;
    std::array<double, 8> runningMin_ = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
    std::array<double, 8> runningMax_ = {{0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}};
};

// --- 3.6 intel_hedt_window (C1@0x8b4d00, sizeof=0x1b0) ---
enum class HedtVoltageSkewMode {
    NormalLinearSkew,       // Radio 1: linear +5 mV bump when v_i < max_vid - 5
    ConservativeMidSkew     // Radio 2: lin + (int)(V_target - lin) / 2 when V_target > lin
};

struct HedtVoltageSkewResult {
    ActionStatus status;
    std::vector<double> computedVoltagesMv;
};

struct HedtRatioSkewResult {
    ActionStatus status;
    unsigned bestCoreCount = 0;
    std::vector<std::uint8_t> perCoreRatios;
    std::vector<std::uint8_t> maxRatioPcWrites;
};

class IntelHedtWindowTool {
public:
    static HedtVoltageSkewResult applyVoltageSkew(
        R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
        double targetMv, HedtVoltageSkewMode skewMode,
        ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    static HedtRatioSkewResult applyRatioSkew(
        R8LowLevelBus &bus, const std::vector<CoreDescriptor> &cores,
        std::uint8_t baseRatio, int pctWorst,
        ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    static ActionStatus startHotkeyLoop(bool isHedt,
                                        ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
};

// --- 3.7 freq_valid (C1@0x82de20, sizeof=0x230, Tier 2 hidden) ---
struct FreqValidRequest {
    unsigned targetCpuIndex = 0;
    std::uint8_t baseRatio = 30u;
    std::uint8_t validationRatio = 60u;
    bool isHybrid = false;
    std::string targetWindowName = "cpuz_x64.exe";
};

class FreqValidTool {
public:
    static constexpr std::uint32_t kSpikeDelay1Us = 3100000u; // 0x2f4d60
    static constexpr std::uint32_t kSpikeDelay2Us = 10000u;   // 0x2710
    static constexpr std::uint32_t kSpikeDelay3Us = 1000000u; // 0xf4240
    static constexpr std::uint32_t kSpikeDelay4Us = 3000100u; // 0x2dc724
    static constexpr std::uint64_t kMsr19aClearMask = 0x13ULL; // clears bits 0, 1, 4 (eax &= 0xffffffec)

    ActionStatus init(R8LowLevelBus &bus, const std::vector<unsigned> &cpus,
                      ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus applyValidation(R8LowLevelBus &bus, PlatformEnv &env,
                                 const FreqValidRequest &req,
                                 ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus closeRestore(R8LowLevelBus &bus, const std::vector<unsigned> &cpus,
                              bool restoreRingDownbin = false,
                              ExecutionMode mode = ExecutionMode::SafeHardwareWrite);

    bool initialized() const { return initialized_; }
    std::uint64_t saved1ad() const { return saved1ad_; }
    std::uint64_t saved1ae() const { return saved1ae_; }
    std::uint64_t saved650() const { return saved650_; }
    bool lastWindowFound() const { return lastWindowFound_; }

private:
    bool initialized_ = false;
    bool lastWindowFound_ = false;
    std::uint64_t saved1ad_ = 0;
    std::uint64_t saved1ae_ = 0;
    std::uint64_t saved650_ = 0;
    std::vector<std::uint64_t> saved19a_;
};

// --- 3.8 intel_report_ui (C1@0x656860, sizeof=0x6e0, Tier 2 hidden) ---
struct IntelReportInputs {
    std::string cpuBrand;
    std::string motherboard;
    bool isGnrSp = false;

    int vrVoltLimitMv = 1720;       // < 1520 -> "VR Volt Limit maybe too low"
    bool pl1Maxed = true;           // false -> "PL1 not maxed out"
    bool pl2Maxed = true;           // false -> "PL2 not maxed out"
    bool tauMaxed = true;           // false -> "TAU not maxed out"
    bool iccmaxDisabled = true;     // false -> "iccmax not disabled"
    bool iccmaxMaxed = true;        // false -> "iccmax not maxed out"
    bool hwGuidedSchEnabled = true; // false -> "HWGuidedSch Not Enabled"
    bool rthDisabled = true;        // false -> "RTH Not Disabled"
    bool dynamicMemEnabled = true;  // false -> "Dynamic_Mem Not Enabled"
    bool vrIccmaxMaxed = true;      // false -> "VR ICCMax not Maxed"
    bool vrFastIccmaxMaxed = true;  // false -> "VR Fast ICCMax not Maxed"
    bool vrTdcEnabled = false;      // true  -> "VR TDC is Enabled"
    bool pppOverride = true;        // false -> "Power Performance Platform NOT Override"
    bool eeTurboDisabled = true;    // false -> "EE_Turbo Not Disabled"
    bool ringEeDisabled = true;     // false -> "Ring_EE Not Disabled"
    bool iaCepDisabled = true;      // false -> "IA_CEP Not Disabled"
};

struct IntelReportOutput {
    ActionStatus status;
    std::vector<std::string> concerns;
    std::vector<std::string> gnrSectionNames;
    std::string fullReportText;
};

class IntelReportUiTool {
public:
    static const std::array<const char *, 15> &gnrSpReportSectionNames();
    static IntelReportOutput generateReport(const IntelReportInputs &in,
                                            PlatformMemCfgSeam *gnrMemCfg = nullptr);
    static ActionStatus saveReport(ProfileStore &store, const std::string &reportText,
                                   const std::string &targetPath = "report.txt",
                                   ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
};

// --- 3.9 arc_oc (C1@0x7472e0, sizeof=0x208, Tier 2 hidden) ---
struct ArcOcApplyRequest {
    double freqOffsetMhz = 0.0;
    double voltOffsetV = 0.0;
    double lockFreqMhz = 0.0;
    double lockVoltV = 0.0;
    double powerLimitW = 0.0;
    double tempLimitC = 0.0;
    bool useLock = false;
};

class ArcOcTool {
public:
    // Q01 FIX: SafeHardwareWrite returns -ENODEV cleanly on IGCL failure;
    // FaithfulElfReplay sets fatalExitRequested=true (witnessing exit(0)).
    ActionStatus init(IgclAdapter &igcl,
                      ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    ActionStatus refresh(IgclAdapter &igcl, std::string &summaryOut);
    ActionStatus apply(IgclAdapter &igcl, const ArcOcApplyRequest &req,
                       ExecutionMode mode = ExecutionMode::SafeHardwareWrite);
    void close(IgclAdapter &igcl);

    bool initialized() const { return initialized_; }
    std::uint32_t adapterCount() const { return adapterCount_; }
    const IgclOcProps &properties() const { return props_; }
    const IgclOcState &state() const { return state_; }
    std::uint32_t lastIgclResult() const { return lastIgclResult_; }

private:
    bool initialized_ = false;
    std::uint32_t adapterCount_ = 0;
    std::uint32_t lastIgclResult_ = kCtlResultSuccess;
    IgclOcProps props_;
    IgclOcState state_;
};

} } } // namespace octool::core::r84_s04b
