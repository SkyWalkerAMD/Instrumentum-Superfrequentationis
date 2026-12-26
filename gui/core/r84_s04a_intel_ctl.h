// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel.h"
#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace octool { namespace core {

// Modular offline capture registry export (returned BY VALUE to match
// board_panel.cpp::findR8PanelAction using RegistryFn = PanelActionTable (*)()).
PanelActionTable r84S04aActions();

namespace r84_s04a {

// ============================================================================
// 0. Execution Policy, Status & Mockable S04a Hardware/Environment Seams
// ============================================================================

enum class R84S04aMode {
    // Default for production/UI: bounded OCMB/MMIO polls, strict exact-size .pro
    // validation (Q18), NULL clkgen guard (Q03), RUN_BUSY bit 31 fix (Q05),
    // proper PCI vendor+device match & post-write poll (Q06), [0..255] NGU clamp
    // + base+offset MMIO (Q10), GetLvrTarget idx<4 bounds check (Q13), CCD1 guard (Q07).
    SafeHardwareWrite,
    // Opt-in offline golden-trace ELF parity mode: witnesses original Linux R8 ELF
    // quirks/hazards safely (never causes UB, NULL deref, or stack overflow).
    FaithfulElfReplay
};

constexpr unsigned kDefaultOcmbMaxPolls = 200u;     // Matches intel_pm3::pm2_done 0xc8 (Q11)
constexpr unsigned kDynamicOcmbMaxPolls = 101u;      // Initial Rdmsr + 0x64 (100) polls
constexpr unsigned kNvlBiosMailboxMaxPolls = 101u;  // Initial Rd_MMIO + 100 polls
constexpr std::size_t kIntelCtl5ProfileBytes = 0x7aau;  // 1962 bytes exact (Q18)
constexpr std::size_t kIntelCtl6ProfileBytes = 0x18f2u; // 6386 bytes exact (Q18)
constexpr std::size_t kMaxProfileCores = 128u;
constexpr std::size_t kMaxVfPointsPerCore = 15u;
constexpr double kOcmbVidScaleMv = 0.9766129;       // 1000 / 1024 mV per OCMB VID step

struct S04aStatus {
    int error = 0; // 0 or negative errno (-EINVAL, -ENODEV, -ETIMEDOUT, -EIO, -ENOTSUP, -EOVERFLOW, -EFAULT)
    bool dialogShown = false;
    bool refreshRequested = false;
    std::string dialogTitle;
    std::string dialogBody;
    std::string spawnedWindow;
    bool quitOnClose = false;
    bool deleteOnClose = false;
    std::vector<std::string> quirksTriggered;
    std::vector<std::string> opsLog;

    void addQuirk(const char *tag) {
        if (!tag) return;
        for (const auto &q : quirksTriggered) {
            if (q == tag) return;
        }
        quirksTriggered.push_back(tag);
    }
};

struct OcmbResult {
    int error = 0;
    std::uint8_t statusByte = 0; // edx[7:0] after completion
    std::uint32_t data = 0;      // eax payload
    std::uint32_t edx = 0;       // full edx readback
    unsigned polls = 0;          // number of Rdmsr(0x150) busy-check reads performed
    bool trailingReadDone = false;
};

// Bounded MSR 0x150 OC Mailbox helper built directly on top of R8LowLevelBus.
class R8OcmbMailbox {
public:
    explicit R8OcmbMailbox(R8LowLevelBus &bus,
                           unsigned maxPolls = kDefaultOcmbMaxPolls,
                           std::uint32_t pollDelayUs = 0u);

    OcmbResult transact(unsigned cpu,
                        std::uint32_t cmdEdx,
                        std::uint32_t dataEax,
                        bool waitCompletion = true,
                        bool trailingRead = false,
                        unsigned maxPollsOverride = 0u);

    OcmbResult transactNvlCore(unsigned cpu,
                               std::uint32_t physId,
                               std::uint32_t baseCmdEdx,
                               std::uint32_t dataEax,
                               bool waitCompletion = true,
                               bool trailingRead = false,
                               unsigned maxPollsOverride = 0u);

    unsigned maxPolls() const { return maxPolls_; }

private:
    R8LowLevelBus &bus_;
    unsigned maxPolls_;
    std::uint32_t pollDelayUs_;
};

// Sysfs PCI device bind/unbind seam (for intel_ctl6::npu_clicked / disable_enable_device).
class R8PciSysfsController {
public:
    virtual ~R8PciSysfsController() = default;
    virtual int setDeviceEnabled(std::uint16_t vendorId,
                                 std::uint16_t deviceId,
                                 bool enable) = 0;
};

// Models disable_enable_device (0x4d3960) PCI vendor/device ID matching (Q06):
// FaithfulElfReplay reproduces the register clobber comparing `device` against `vid`;
// SafeHardwareWrite compares `vendor == expectedVendor && device == expectedDevice`.
bool matchPciSysfsIds(const std::string &sysfsVendorHex,
                      const std::string &sysfsDeviceHex,
                      std::uint16_t expectedVendor,
                      std::uint16_t expectedDevice,
                      R84S04aMode mode,
                      bool *q06BugWitnessed = nullptr);

// External clockgen clkgen_9595 seam (nullable in intel_ctl6 when has_ext_clkgen == 0).
class R8Clkgen9595 {
public:
    virtual ~R8Clkgen9595() = default;
    virtual float getButtonStep() const = 0;
    virtual void setButtonStep(float step) = 0;
    virtual int getCpuMhz(double &outMhz) = 0;
    virtual int getPcieMhz(double &outMhz) = 0;
    virtual int applyCpuMhz(double mhz) = 0;
    virtual int applyPcieMhz(double mhz) = 0;
};

// SET_DYNAMIC_FREQ(int) seam (1=enable, 2=disable on NVL/ARL).
class R8DynamicFreqControl {
public:
    virtual ~R8DynamicFreqControl() = default;
    virtual int setDynamicFreq(int modeValue) = 0;
};

// PRIMEIT::stressit_cmdstop seam for intel_ctl{2,3,5,6}_Working_Thread.
class R8PrimeStressControl {
public:
    virtual ~R8PrimeStressControl() = default;
    virtual int stressitCmdStop() = 0;
};

// Profile storage seam (.pro binary / CSV).
class R8ProfileStore {
public:
    virtual ~R8ProfileStore() = default;
    virtual int readBytes(const std::string &path, std::vector<std::uint8_t> &out) = 0;
    virtual int writeBytes(const std::string &path, const std::vector<std::uint8_t> &data) = 0;
};

// Platform / board / CPU / process discovery seam.
class R8PlatformEnv {
public:
    virtual ~R8PlatformEnv() = default;
    virtual std::string motherboardName() const = 0;
    virtual std::string cpuBrandString() const = 0;
    virtual bool isProcessRunning(const std::string &name) const = 0;
};

// Processor topology & fused-table model (My_Processor_Cores + NVL/GNR phys-ID table).
struct R8CoreTopology {
    unsigned logicalCores = 8u;
    unsigned physicalCores = 8u;
    unsigned pCoreCount = 4u;
    unsigned eCoreCount = 4u;
    unsigned ccdCount = 2u;
    int overallSp = 120;
    std::vector<std::uint8_t> coreTypes;   // 1 = P-core, 0 = E-core
    std::vector<std::uint32_t> physIds;    // NVL GLOBAL_NVL_MEM_CFG[+0xdd8][core]
    std::vector<unsigned> ccdOfCore;       // 0..ccdCount-1
    std::vector<int> fusedRatios;          // per-core fused ratio
    std::vector<int> fusedVidsMv;          // per-core fused VID (mV)
    std::vector<int> favoredIndices;       // favored core indices (for "*" prefix)
};

// ============================================================================
// 1. MainWindow::on_actionControls_triggered (0x90d450) Dispatch Model
// ============================================================================

struct ControlsLaunchContext {
    bool isAmd = false;
    bool isNvl = false;
    bool isGnrSp = false;
    bool isArl = false;
    bool isAdl = false;
    unsigned coreCount = 8u;
    int intelHedtId = -1; // is_intel_hedt() != -1 -> intel_ctl2
    // NVL get_oc_ok(lock, en, optin) outputs
    bool nvlOcLock = false;
    bool nvlOcEnabled = true;
    bool nvlOcOptIn = true;
};

struct ControlsLaunchDecision {
    int error = 0;
    bool launched = false;
    bool restrictedReadOnly = false; // intel_ctl6(nullptr, !oc_ok)
    std::string targetClass;         // "intel_ctl6", "intel_ctl5", "intel_ctl3", "intel_ctl2", "intel_ctl"
    bool warningShown = false;
    std::string warningTitle;
    std::string warningBody;
    bool quitOnClose = false;        // Qt::WA_QuitOnClose (0x4c)
    bool deleteOnClose = false;      // Qt::WA_DeleteOnClose (0x37)
};

ControlsLaunchDecision resolveControlsLaunch(const ControlsLaunchContext &ctx);

// ============================================================================
// 2. Group A -- Embedded & Sub-Widget State Models (4 Classes, 0 HW I/O)
// ============================================================================

enum class IntelVoltageMode {
    Adaptive = 0,
    Manual = 1,
    Offset = 2
};

// 2.1 intel_ctl_left (C1@0x6358c0, sizeof=0x38, 91 widgets, embedded in intel_ctl5)
struct IntelCtlLeftState {
    static constexpr std::size_t kElfSizeof = 0x38u;
    static constexpr std::size_t kWidgetCount = 91u;
    static constexpr std::uint64_t kCtorVa = 0x6358c0ULL;

    std::array<std::string, 8> actCore{};
    std::array<std::string, 8> trl{};
    std::array<std::string, 3> synchCu{};       // Synch All CU0/1/2
    std::string topCoresAddBin;                 // Top ... cores/CU + 1bin
    unsigned domainIndex = 0u;
    std::string voltageLine;
    IntelVoltageMode voltageMode = IntelVoltageMode::Adaptive;
    std::string ringRatio;
    std::array<std::string, 3> cuMinFclk{};
    std::array<std::string, 3> cuMaxFclk{};
    std::string iodSouthMinFclk;
    std::string iodSouthMaxFclk;
    std::string iodNorthMinFclk;
    std::string iodNorthMaxFclk;
    std::string cpuBclk;
    std::string socBclk;
    unsigned settingIndex = 0u;                 // domain_2
    std::string settingValue;                   // value_to_write
    std::string coreToUse;
    std::string spLabel = "Overall SP: 90";
};

// 2.2 intel_ctl_left2 (C1@0x6406d0, sizeof=0x38, 157 widgets, embedded in intel_ctl6)
struct IntelCtlLeft2State {
    static constexpr std::size_t kElfSizeof = 0x38u;
    static constexpr std::size_t kWidgetCount = 157u;
    static constexpr std::uint64_t kCtorVa = 0x6406d0ULL;

    std::array<std::string, 8> d0PAct{};
    std::array<std::string, 8> d0PTrl{};
    std::array<std::string, 8> d0EAct{};
    std::array<std::string, 8> d0ETrl{};
    std::array<std::string, 8> d1PAct{};
    std::array<std::string, 8> d1PTrl{};
    std::array<std::string, 8> d1EAct{};
    std::array<std::string, 8> d1ETrl{};
    std::string synchCu0P;
    std::string synchCu1P;
    std::string synchCu0E;
    std::string synchCu1E;
    std::string pModulesAddBin;
    std::string eModulesAddBin;
    unsigned domainIndex = 0u;
    std::string voltageLine;
    IntelVoltageMode voltageMode = IntelVoltageMode::Adaptive;
    std::string ringRatio;
    std::string cu0MinFclk;
    std::string cu0MaxFclk;
    std::string cu1MinFclk;
    std::string cu1MaxFclk;
    std::string safRatio;   // d1_69 ("SAF Ratio" / Apply NGU)
    std::string gtRatio;    // d1_70 ("GT Ratio" / Apply GT)
    std::string npuRatio;   // d1_71 ("NPU Ratio" / Apply NPU)
    bool dynamicMemOn = false;
    std::string cpuBclk;
    std::string socBclk;
    std::string pcieBclk;
    unsigned settingIndex = 0u;
    std::string settingValue;
    std::string coreToUse;
    std::string spLabel = "Overall SP: 90";
};

// 2.3 gnr_vidtable (C1@0x57eb90, sizeof=0xe8, 0 HW I/O)
struct GnrVidTableRow {
    unsigned index = 0u;
    bool favored = false;
    std::string label; // "*Core<N>" if favored, else "Core<N>" (or "Ring<N>")
    int ratio = 0;
    double vidMv = 0.0;
};

struct GnrVidTableModel {
    static constexpr std::size_t kElfSizeof = 0xe8u;
    static constexpr std::uint64_t kCtorVa = 0x57eb90ULL;

    int error = 0;
    std::string windowTitle = "GNR VID Table";
    std::array<std::string, 2> tabNames{{"Core", "Ring"}};
    std::string widthReferenceLabel = "*Core255";
    std::vector<GnrVidTableRow> coreRows;
    std::vector<GnrVidTableRow> ringRows;
};

GnrVidTableModel buildGnrVidTable(const std::vector<double> &coreVids,
                                  const std::vector<int> &coreRatios,
                                  const std::vector<double> &ringVids,
                                  const std::vector<int> &ringRatios,
                                  const std::vector<int> &favoredIndices);

// 2.4 specific_core_widget (C1@0x5f49d0, sizeof=0xc8, 0 HW I/O)
struct SpecificCoreRow {
    unsigned coreIndex = 0u;
    unsigned ccdIndex = 0u;
    bool isECore = false;
    int vidRank = 0;
    int fusedRatio = 0;
    int fusedVidMv = 0;
    std::string coreLabel;
    std::string ratioText;
    std::string voltageMvText;
    std::string offsetMvText;
    bool overrideChecked = false;
};

class SpecificCoreWidgetModel {
public:
    static constexpr std::size_t kElfSizeof = 0xc8u;
    static constexpr std::uint64_t kCtorVa = 0x5f49d0ULL;
    static constexpr double kLineHeightScale = 1.94;

    SpecificCoreWidgetModel() = default;
    void initialize(unsigned coreCount, int modeFlags, const R8CoreTopology *topo = nullptr);

    std::size_t rowCount() const { return rows_.size(); }
    int modeFlags() const { return modeFlags_; }
    bool sortedByRank() const { return sortedByRank_; }
    std::string sortButtonLabel() const { return sortedByRank_ ? "Sort by Index" : "Sort by Rank"; }
    std::vector<SpecificCoreRow> &rows() { return rows_; }
    const std::vector<SpecificCoreRow> &rows() const { return rows_; }

    // Pure UI operations mirroring intel_ctl6 slots:
    // PB9 (0x60f4f0): copy core 0 Override checkbox to all cores
    std::size_t synchAllOverridesFromCore0();
    // synch_cu0_v (0x60db20) / synch_cu1_v (0x60e0f0): copy 1st core voltage in CCD to CCD peers
    std::size_t synchCcdVoltageFromFirst(unsigned ccdIndex);
    // sort_but_clicked (0x61b0d0): toggle sort between vidRank ascending and coreIndex ascending
    void toggleSortOrder();

private:
    int modeFlags_ = 0;
    bool sortedByRank_ = false;
    std::vector<SpecificCoreRow> rows_;
};

// ============================================================================
// 3. Group B Shared Helpers: nova_lake_cpu, OCTVB_NVL, OCTVB_ARL, Granular, NGU
// ============================================================================

// 3.1 nova_lake_cpu (all 10 methods verified from New ELF 0x24e7e0..0x24ef46)
struct NovaLakeDllBwCb {
    std::uint32_t bw = 0u;  // (v >> 23) & 0xf
    std::uint32_t cb1 = 0u; // (v >> 27) & 0x3
    std::uint32_t cb2 = 0u; // (v >> 21) & 0x3
};

struct NovaLakeLvrRail {
    unsigned index = 0u;
    std::uint32_t mmioOffset = 0u;
    std::uint32_t rawValue = 0u;
    bool enabled = false;     // Rail 4 (0xa030) checks bit 21 (0x200000); all others bit 12 (0x1000)
    std::uint32_t targetMv = 0u;
};

struct NovaLakeInitResult {
    int error = 0;
    std::uint64_t mchbarBase = 0u;
    bool pci461dFound = false;
    std::uint32_t ocmb0005Data = 0u;
    std::uint32_t ocmb0205Data = 0u;
};

class NovaLakeCpu {
public:
    static constexpr std::uint32_t kSaPerfStatusOffset = 0x5918u;
    static constexpr std::uint32_t kSaPllStatusOffset = 0x5848u;
    static constexpr std::uint64_t kDefaultRegbar = 0xfe000000ULL;
    static constexpr std::uint32_t kBandgapOffset = 0x1f64u;
    static constexpr std::uint32_t kMemssQclkOffset = 0x12908u;
    static constexpr std::uint32_t kGeardownOffset = 0xe088u;
    static constexpr std::uint32_t kDllBwCbOffset = 0x2804u;
    static constexpr std::uint32_t kDefaultLvrBaseMv = 800u;

    explicit NovaLakeCpu(std::uint64_t mchbarBase = 0xfed10000ULL,
                         std::uint64_t regbar = kDefaultRegbar,
                         std::uint32_t lvrBaseMv = kDefaultLvrBaseMv);

    // 1. nova_lake_cpu::C1 (0x24e870)
    NovaLakeInitResult init(R8LowLevelBus &bus,
                            R84S04aMode mode = R84S04aMode::SafeHardwareWrite,
                            unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);
    // 2. get_sa_perf_status (0x24e7e0)
    int getSaPerfStatus(R8LowLevelBus &bus, std::uint64_t &out) const;
    // 3. get_ipu_ratio (0x24e7f0)
    int getIpuRatio(R8LowLevelBus &bus, std::uint32_t &out) const;
    // 4. get_sav_vid (0x24e810)
    int getSavVid(R8LowLevelBus &bus, std::uint32_t &outMv) const;
    // 5. get_sa_pll_status (0x24e860)
    int getSaPllStatus(R8LowLevelBus &bus, std::uint64_t &out) const;
    // 6. bandgap_bypass (0x24edf0) - saves/swaps/restores active MMIO base to regbar
    int bandgapBypass(R8LowLevelBus &bus, std::uint32_t &outBit);
    // 7. get_memss_qclk_ratio (0x24ee30)
    int getMemssQclkRatio(R8LowLevelBus &bus, std::uint32_t &outRatio) const;
    // 8. get_geardown (0x24ee50)
    int getGeardown(R8LowLevelBus &bus, std::uint32_t &outBit) const;
    // 9. get_dll_bw_cb (0x24ee70)
    int getDllBwCb(R8LowLevelBus &bus, NovaLakeDllBwCb &out) const;
    // 10. GetLvrTarget (0x24eec0) - Q13 bounds check idx < 4!
    int getLvrTarget(std::uint32_t raw,
                     std::uint32_t idx,
                     std::uint32_t &outMv,
                     R84S04aMode mode = R84S04aMode::SafeHardwareWrite,
                     bool *q13OobWitnessed = nullptr) const;
    // 11. get_lvr_rails (0x3cd730) - 10 MCHBAR LVR MMIO regs (rail 4 = 0xa030 bit 21; others bit 12)
    int getLvrRails(R8LowLevelBus &bus,
                    std::vector<NovaLakeLvrRail> &outRails,
                    R84S04aMode mode = R84S04aMode::SafeHardwareWrite) const;

    std::uint64_t mchbarBase() const { return mchbarBase_; }
    std::uint64_t regbar() const { return regbar_; }
    std::uint32_t lvrBaseMv() const { return lvrBaseMv_; }

private:
    std::uint64_t mchbarBase_;
    std::uint64_t regbar_;
    std::uint32_t lvrBaseMv_;
};

// 3.2 Rd_Core_Pll_Ratio_Voltage_New (0x38fac0): MSR 0x196 -> freq (16.67) & VID (2.5)
int rdCorePllRatioVoltageNew(R8LowLevelBus &bus,
                             unsigned cpu,
                             double &freqMhzOut,
                             int &vidMvOut);

// 3.3 set_granular_frequency_minus (0x38cf80) + CSWTCH.7390 (0x1646020)
const std::array<double, 5> &granularStepTableCswtch7390(); // {50.0, 33.33, 25.0, 100.0, 16.67}
double granularStepMhzForCode(std::uint32_t stepCode);

struct GranularMinusResult {
    int error = 0;
    std::uint32_t stepCode = 0u;
    double stepMhz = 100.0;
    int computedBins = 0;
    std::uint32_t writtenEax = 0u;
    bool postWritePolled = false;
    bool q12NoPollWitnessed = false;
};

GranularMinusResult setGranularFrequencyMinus(R8LowLevelBus &bus,
                                              const R8CoreTopology &topo,
                                              unsigned coreIdx,
                                              double deltaMhz,
                                              bool isNvl,
                                              R84S04aMode mode = R84S04aMode::SafeHardwareWrite,
                                              unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);

// Secret "12345" suffix parser for intel_ctl6::on_pushButton_8_clicked (Q17)
struct GranularSuffixParseResult {
    int error = 0;
    bool hasSecretSuffix = false;
    double baseRatio = 0.0;
    int extraStep = 0;
    int targetIntegerRatio = 0;
    double granularDeltaMhz = 0.0;
};

GranularSuffixParseResult parseIntelCtl6RatioInput(const std::string &text,
                                                   R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

// 3.4 wrratio (0x386060) & rd_fused_pcratio (0x3858f0)
int wrRatio(R8LowLevelBus &bus,
            const R8CoreTopology &topo,
            unsigned coreIdx,
            std::uint8_t ratio,
            bool isNvl,
            unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);

int rdFusedPcRatio(R8LowLevelBus &bus,
                   const R8CoreTopology &topo,
                   unsigned coreIdx,
                   bool isNvl,
                   std::uint8_t &outRatio,
                   unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);

// 3.4b set_percore_nvl_global_offset (0x3954e0 per-core & 0x3956b0 domain/CCD):
// OCMB 0x80000033 with 11-bit signed offset + bounded 0x04/0x12 stepdown retry.
int setPercoreNvlGlobalOffset(R8LowLevelBus &bus,
                              const R8CoreTopology &topo,
                              unsigned coreIdx,
                              int offsetMv,
                              unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);

int setPercoreNvlGlobalOffsetDomain(R8LowLevelBus &bus,
                                    const R8CoreTopology &topo,
                                    int offsetMv,
                                    unsigned hwDomain,
                                    unsigned ccd,
                                    unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);

// 3.5 set_ngu_ratio (0x2c8a60) - Q10 remediation (<0 clamp + safe base+offset MMIO)
struct SetNguResult {
    int error = 0;
    int requestedRatio = 0;
    int effectiveRatio = 0;
    bool clampedLow = false;
    bool clampedHigh = false;
    bool q10NegativeWrapWitnessed = false;
    bool q10BaseOmissionWitnessed = false;
    std::vector<std::uint64_t> mmioWriteAddresses;
};

SetNguResult setNguRatio(R8LowLevelBus &bus,
                         bool isNvl,
                         std::uint64_t mchbarBase,
                         int ratio,
                         R84S04aMode mode = R84S04aMode::SafeHardwareWrite,
                         unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);

// 3.6 OCTVB_NVL (0x395dd0 / 0x396250 / 0x396730 / 0x3969e0)
struct OctvbPointPair {
    int temp0C = 0; // clamped <= 100 (0x64)
    int ratio0 = 0;
    int temp1C = 0; // clamped <= 105 (0x69)
    int ratio1 = 0;

    OctvbPointPair() = default;
    OctvbPointPair(int t0, int r0, int t1, int r1)
        : temp0C(t0), ratio0(r0), temp1C(t1), ratio1(r1) {}
};

struct OctvbNvlData {
    std::vector<OctvbPointPair> perCore;
    std::vector<OctvbPointPair> pCoreTrl;
    std::vector<OctvbPointPair> eCoreTrl;
};

class OctvbNvl {
public:
    static constexpr int kPoint0MaxTempC = 100; // 0x64
    static constexpr int kPoint1MaxTempC = 105; // 0x69

    int getPercore(R8LowLevelBus &bus,
                   const R8CoreTopology &topo,
                   OctvbNvlData &data,
                   unsigned maxOcmbPolls = kDefaultOcmbMaxPolls) const;

    int setPercore(R8LowLevelBus &bus,
                   const R8CoreTopology &topo,
                   OctvbNvlData &data,
                   unsigned maxOcmbPolls = kDefaultOcmbMaxPolls) const;

    int getTrl(R8LowLevelBus &bus,
               unsigned pTrlCount,
               unsigned eTrlCount,
               OctvbNvlData &data,
               unsigned maxOcmbPolls = kDefaultOcmbMaxPolls) const;

    int setTrl(R8LowLevelBus &bus,
               OctvbNvlData &data,
               unsigned maxOcmbPolls = kDefaultOcmbMaxPolls) const;
};

// 3.7 OCTVB_ARL (used by intel_ctl3::PB11/PB12)
class OctvbArl {
public:
    int getPercore2(R8LowLevelBus &bus,
                    unsigned coreCount,
                    OctvbNvlData &data,
                    unsigned maxOcmbPolls = kDefaultOcmbMaxPolls) const;

    int setPercore2(R8LowLevelBus &bus,
                    OctvbNvlData &data,
                    unsigned maxOcmbPolls = kDefaultOcmbMaxPolls) const;

    int getTrl2(R8LowLevelBus &bus,
                unsigned pTrlCount,
                unsigned eTrlCount,
                OctvbNvlData &data,
                unsigned maxOcmbPolls = kDefaultOcmbMaxPolls) const;

    int setTrl2(R8LowLevelBus &bus,
                OctvbNvlData &data,
                unsigned maxOcmbPolls = kDefaultOcmbMaxPolls) const;
};

// ============================================================================
// 4. Shared Worker Model (intel_ctl{2,3,5,6}_Working_Thread / Working_Thread2)
// ============================================================================

enum class IntelCtlWorkerFamily {
    IntelCtl2,
    IntelCtl3,
    IntelCtl5,
    IntelCtl6
};

struct IntelCtlWorkerResult {
    int error = 0;
    bool stressStopInvoked = false;
    bool linuxNoOpStub = false;
    bool notSupportedOnLinux = false;
    std::string formattedCommand;
};

IntelCtlWorkerResult runIntelCtlWorkingThread1(IntelCtlWorkerFamily family,
                                               R8PrimeStressControl &primer);

IntelCtlWorkerResult runIntelCtlWorkingThread2(IntelCtlWorkerFamily family,
                                               const std::string &coreList,
                                               const std::string &groupArg,
                                               const R8PlatformEnv *env,
                                               R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

// ============================================================================
// 5. Group B -- intel_ctl6 (Nova Lake Controls, 10 R8 Changed Methods)
// ============================================================================

struct IntelCtl6Domain2Entry {
    unsigned index;
    const char *name;
    std::uint32_t msr;        // 0 if OCMB/helper
    std::uint32_t ocmbGetCmd; // 0 if MSR
    std::uint32_t ocmbSetCmd; // 0 if MSR
    unsigned bitLo;
    unsigned bitHi;
};

const std::vector<const char *> &intelCtl6VoltageDomains(); // 10 NVL voltage domains
const std::vector<IntelCtl6Domain2Entry> &intelCtl6Domain2Catalog(); // 45 entries (19 base + 16 POWER_CTL + 10 VR_MISC_CONFIG)

// Binary 0x18f2-byte NVL .pro profile structure (exact ELF pseudo-0x62aa80/0x62d720 wire layout)
struct IntelCtl6BinaryProfile {
    std::array<std::uint8_t, 32> reservedHeader{}; // +0x0000..+0x001f (32B reserved)
    float cpuBclkMhz = 100.0f;                     // +0x0020 u16 * 100
    float socBclkMhz = 100.0f;                     // +0x0022 u16 * 100
    float pcieBclkMhz = 100.0f;                    // +0x0024 u16 * 100
    std::uint8_t flags = 0u;                       // +0x1692 (checkbox flag)
    std::array<std::uint8_t, kMaxProfileCores> perCoreRatios{};    // +0x0026..+0x00a5
    std::array<std::uint32_t, kMaxProfileCores> perCoreOcmb0010{}; // +0x00a6..+0x02a5
    std::array<std::uint32_t, kMaxProfileCores> perCoreOcmb0026{}; // +0x02a6..+0x04a5
    std::array<std::uint32_t, kMaxProfileCores> perCoreOcmb0210{}; // +0x04a6..+0x06a5
    std::array<std::array<std::int16_t, kMaxVfPointsPerCore>, kMaxProfileCores> perCoreVfOffsets{}; // +0x06a6..+0x15a5
    std::array<std::uint8_t, kMaxProfileCores> perCoreVfCounts{};  // +0x15a6..+0x1625
    std::uint32_t gtOcmb110 = 0u;                  // +0x1626 (local_312)
    std::uint32_t memssOcmb610 = 0u;               // +0x162a (local_30e)
    std::uint32_t safOcmb710 = 0u;                 // +0x162e (local_30a)
    std::uint32_t npuOcmb810 = 0u;                 // +0x1632 (local_306)
    std::uint8_t reserved1636 = 0u;                // +0x1636 (local_302)
    std::uint8_t nguRatio = 0u;                    // +0x1637 (local_301)
    std::array<std::uint8_t, 8> ccd0PTrl{};        // +0x1638 (local_300)
    std::array<std::uint8_t, 8> ccd0PCounts{{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}}; // +0x1640 (local_2f8)
    std::array<std::uint8_t, 8> ccd1PTrl{};        // +0x1648 (local_2f0)
    std::array<std::uint8_t, 8> ccd1PCounts{{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}}; // +0x1650 (local_2e8)
    std::array<std::uint8_t, 8> ccd0ETrl{};        // +0x1658 (local_2e0)
    std::array<std::uint8_t, 8> ccd0ECounts{{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}}; // +0x1660 (local_2d8)
    std::array<std::uint8_t, 8> ccd1ETrl{};        // +0x1668 (local_2d0)
    std::array<std::uint8_t, 8> ccd1ECounts{{1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u}}; // +0x1670 (local_2c8)
    std::uint32_t ocmb0014 = 0u;                   // +0x1678 (local_2c0 -> 0x80000015)
    std::uint32_t ocmb0018 = 0u;                   // +0x167c (local_2bc -> 0x80000019)
    std::uint32_t ocmb0016 = 0u;                   // +0x1680 (local_2b8 -> 0x80000017)
    std::uint32_t ocmb001a = 0u;                   // +0x1684 (local_2b4 -> 0x8000001b)
    std::uint32_t ocmb0020 = 0u;                   // +0x1688 (local_2b0 -> 0x80000021)
    std::uint16_t coreCount = 0u;                  // +0x168c (local_2ac)
    std::uint8_t gtRatio = 0u;                     // convenience low byte synced with gtOcmb110
    std::uint8_t memssRatio = 0u;                  // convenience low byte synced with memssOcmb610
    std::uint8_t npuRatio = 0u;                    // convenience low byte synced with npuOcmb810
    std::uint8_t ufsCcd0Min = 0u;                  // +0x1690 (local_2a8)
    std::uint8_t ufsCcd0Max = 0u;                  // +0x168e (local_2aa)
    std::uint8_t ufsCcd1Min = 0u;                  // +0x1691 (local_2a7)
    std::uint8_t ufsCcd1Max = 0u;                  // +0x168f (local_2a9)
    std::uint8_t ringVfCount = 0u;                 // +0x1693 (local_2a5)
    std::array<std::int16_t, kMaxVfPointsPerCore> ringVfOffsets{}; // +0x1694..+0x16b1 (local_2a4)
    std::array<OctvbPointPair, 8> octvbPTrl{};     // +0x16b2..+0x16d1 (SoA planar 4x8B)
    std::array<OctvbPointPair, 8> octvbETrl{};     // +0x17d2..+0x17f1 (SoA planar 4x8B)
    std::array<OctvbPointPair, 64> octvbPerCore{}; // +0x16d2..+0x17d1 (P-core SoA planar 4x64B)
    std::array<OctvbPointPair, 64> octvbEPerCore{};// +0x17f2..+0x18f1 (E-core SoA planar 4x64B)
};

std::vector<std::uint8_t> serializeIntelCtl6Profile(const IntelCtl6BinaryProfile &profile);

struct ProfileDecodeResult {
    int error = 0;
    std::size_t actualBytes = 0u;
    std::size_t expectedBytes = 0u;
    bool undersizedRejected = false;
    bool oversizedRejected = false;
    bool wouldOverflowStack = false;
    std::string dialogTitle;
    std::string dialogBody;
};

ProfileDecodeResult deserializeIntelCtl6Profile(const std::vector<std::uint8_t> &bytes,
                                                IntelCtl6BinaryProfile &out,
                                                R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

struct IntelCtl6WaterPresetResult {
    int error = 0;
    int baseSp = 0;
    double deltaSpMhz = 0.0;
    double target2CoreMhz = 0.0;
    double target4CoreMhz = 0.0;
    double targetAllCoreMhz = 0.0;
    double voltage2CoreMv = 0.0;
    double voltage4CoreMv = 0.0;
    double voltageAllCoreMv = 0.0;
    std::uint32_t pl1Pl2Watts = 600u; // 0x258
    S04aStatus status;
};

struct IntelCtl6Deps {
    R8LowLevelBus *bus = nullptr;
    R8EcTransport *ec = nullptr;
    R8SmbusI2cTransport *mbSmb = nullptr;       // NEW R8 [this+0x308] MB_SMB fallback
    R8Clkgen9595 *clkgen = nullptr;             // [this+0x300] nullable when !hasExtClkgen!
    R8DynamicFreqControl *dynFreq = nullptr;
    R8PciSysfsController *pciSysfs = nullptr;
    R8ProfileStore *profileStore = nullptr;
    R8PlatformEnv *env = nullptr;
    R8PrimeStressControl *primer = nullptr;
};

class IntelCtl6Controller {
public:
    static constexpr std::size_t kElfSizeofNew = 0x310u;
    static constexpr std::size_t kElfSizeofOld = 0x308u;

    IntelCtl6Controller(const R8CoreTopology &topo,
                        std::uint64_t mchbarBase = 0xfed10000ULL,
                        bool restrictedReadOnly = false,
                        unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);

    // 1. Constructor / initialization (R8 #1: MB_SMB 0xd2 fallback, 0.1f step, single XOC connect)
    S04aStatus init(const IntelCtl6Deps &deps,
                    R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // 2. on_dynamic_clicked (R8 #2: SET_DYNAMIC_FREQ + 100ms + 101-poll 0x8040001e / 0x8020001e)
    S04aStatus onDynamicClicked(const IntelCtl6Deps &deps,
                                R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // 3. refresh (R8 #3: uses nova_lake_cpu::get_sa_pll_status)
    S04aStatus refresh(const IntelCtl6Deps &deps,
                       R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // 4. on_pushButton_8_clicked (R8 #4: secret "12345" suffix + CSWTCH.7390 + Voltage Rule)
    S04aStatus onApplySpecificCores(const IntelCtl6Deps &deps,
                                    bool voltageRuleChecked,
                                    bool prioritizeCcd0,
                                    R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // 5. on_pushButton_5_clicked & synch_alle_clicked (R8 #5: toDouble fractional granular support)
    S04aStatus onSynchAllP(const IntelCtl6Deps &deps,
                           const std::string &ratioText,
                           R84S04aMode mode = R84S04aMode::SafeHardwareWrite);
    S04aStatus onSynchAllE(const IntelCtl6Deps &deps,
                           const std::string &ratioText,
                           R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // 6. apply_fabric_clicked & on_pushButton_clicked (R8 #6)
    S04aStatus onApplyVoltage(const IntelCtl6Deps &deps,
                              unsigned domainIndex,
                              IntelVoltageMode vmode,
                              const std::string &voltageMvText,
                              R84S04aMode mode = R84S04aMode::SafeHardwareWrite);
    S04aStatus onApplyFabric(const IntelCtl6Deps &deps,
                             unsigned ccd0Min, unsigned ccd0Max,
                             unsigned ccd1Min, unsigned ccd1Max,
                             double fabricFreqMhz,
                             R84S04aMode mode = R84S04aMode::SafeHardwareWrite,
                             bool applyVoltageRule = true);

    // 7. npu_clicked (R8 #7 + Q06: disable_enable_device 0x8086:0xd71d + bounded OCMB 0x80000810/11)
    S04aStatus onApplyNpu(const IntelCtl6Deps &deps,
                          const std::string &ratioText,
                          R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // 8. on_pushButton_11_clicked / on_pushButton_12_clicked (R8 #8 + Q18: 0x18f2 binary .pro + wrratio + OCTVB_NVL)
    S04aStatus onSaveProfile(const IntelCtl6Deps &deps,
                             const std::string &path,
                             const IntelCtl6BinaryProfile &profile);
    S04aStatus onLoadProfile(const IntelCtl6Deps &deps,
                             const std::string &path,
                             IntelCtl6BinaryProfile &loadedOut,
                             R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // 9. on_pushButton_7_clicked (Q03: NULL clkgen_9595* guard when hasExtClkgen == false)
    S04aStatus onApplyBclk(const IntelCtl6Deps &deps,
                           const std::string &cpuBclkText,
                           const std::string &pcieBclkText,
                           R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // 10. on_pushButton_6_clicked (Q07: uninit eax & CCD1 guard)
    S04aStatus onApplyRing(const IntelCtl6Deps &deps,
                           const std::string &ringRatioText,
                           R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // 11. water_preset_clicked ("698/696/674/676/678" Water-Cooled Preset)
    IntelCtl6WaterPresetResult onWaterPreset(const IntelCtl6Deps &deps,
                                             R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // 12. Remaining slots (PB2 TRL, PB3 Maxout, PB4 45 settings, +1bin P/E, PB13 Loop Boost, NGU, GT, XOC, VID table)
    S04aStatus onApplyRatioLimits(const IntelCtl6Deps &deps,
                                  const std::array<std::uint8_t, 8> &ccd0PRatios,
                                  const std::array<std::uint8_t, 8> &ccd0PCounts,
                                  const std::array<std::uint8_t, 8> &ccd0ERatios,
                                  const std::array<std::uint8_t, 8> &ccd0ECounts,
                                  const std::array<std::uint8_t, 8> &ccd1PRatios,
                                  const std::array<std::uint8_t, 8> &ccd1ERatios);
    S04aStatus onAddBinModules(const IntelCtl6Deps &deps,
                               bool isECore,
                               unsigned topModulesPerCu,
                               R84S04aMode mode = R84S04aMode::SafeHardwareWrite);
    S04aStatus onLoopBoostCurve(const IntelCtl6Deps &deps,
                                unsigned maxGroups,
                                R84S04aMode mode = R84S04aMode::SafeHardwareWrite);
    S04aStatus onMaxoutAllLimits(const IntelCtl6Deps &deps);
    S04aStatus onWriteSetting(const IntelCtl6Deps &deps,
                              unsigned settingIndex,
                              const std::string &valueText);
    S04aStatus onApplyNgu(const IntelCtl6Deps &deps,
                          const std::string &ratioText,
                          R84S04aMode mode = R84S04aMode::SafeHardwareWrite);
    S04aStatus onApplyGt(const IntelCtl6Deps &deps,
                         const std::string &ratioText,
                         R84S04aMode mode = R84S04aMode::SafeHardwareWrite);
    S04aStatus onXocClicked() const;
    GnrVidTableModel buildVidTable() const;

    // Accessors
    bool hasExtClkgen() const { return hasExtClkgen_; }
    bool usedMbSmbFallback() const { return usedMbSmbFallback_; }
    bool dynamicMemOn() const { return dynamicMemOn_; }
    bool restrictedReadOnly() const { return restrictedReadOnly_; }
    bool isMaximusOrVzedc() const { return isMaximusOrVzedc_; }
    unsigned xocConnectCount() const { return xocConnectCount_; }
    std::uint64_t lastSaPllStatus() const { return lastSaPllStatus_; }
    unsigned lastDynamicPolls() const { return lastDynamicPolls_; }
    IntelCtlLeft2State &leftPanel() { return left_; }
    const IntelCtlLeft2State &leftPanel() const { return left_; }
    SpecificCoreWidgetModel &coreWidget() { return coresWidget_; }
    const SpecificCoreWidgetModel &coreWidget() const { return coresWidget_; }
    NovaLakeCpu &cpu() { return nvlCpu_; }
    const NovaLakeCpu &cpu() const { return nvlCpu_; }

private:
    R8CoreTopology topo_;
    NovaLakeCpu nvlCpu_;
    bool restrictedReadOnly_ = false;
    unsigned maxOcmbPolls_ = kDefaultOcmbMaxPolls;
    bool hasExtClkgen_ = false;
    bool usedMbSmbFallback_ = false;
    bool dynamicMemOn_ = false;
    bool isMaximusOrVzedc_ = false;
    unsigned xocConnectCount_ = 1u; // Duplicate PB14 connection removed in R8
    std::uint64_t lastSaPllStatus_ = 0u;
    unsigned lastDynamicPolls_ = 0u;
    IntelCtlLeft2State left_;
    SpecificCoreWidgetModel coresWidget_;
};

// ============================================================================
// 6. Group C -- intel_ctl2, intel_ctl3 (ARL), intel_ctl5 (GNR-SP)
// ============================================================================

// 6.1 intel_ctl2 (C1@0x89d880, sizeof=0x3c0, ADL/RPL >24C & W790 HEDT, CSV .pro)
const std::vector<const char *> &intelCtl2VoltageDomains(bool additionalFivrRails); // 6 vs 10
const std::vector<const char *> &intelCtl2Domain2Names(); // 29 settings

struct IntelCtl2CsvProfile {
    std::array<double, 8> pCoreRatios{};
    std::array<double, 8> pCoreCounts{};
    std::array<double, 8> eCoreRatios{};
    std::array<double, 8> eCoreCounts{};
    double bclkMhz = 100.0;
    double pcieMhz = 100.0;
    std::vector<double> perCoreRatios;
    std::vector<double> perCoreVoltagesMv;
    std::vector<double> perCoreOverrides;
    std::vector<double> perCoreOffsetsMv;
    double syncLockFlag = 0.0;
    std::array<double, 2> cacheRatio620{}; // {max, min}
    std::array<double, 2> ringOcmb210{};   // {lo16, hi16}
    std::array<double, 2> tvbOcmb018{};    // {lo16, hi16}
    std::vector<double> coreVfOffsetsMv;
    std::vector<double> ringVfOffsetsMv;
    std::vector<std::array<double, 5>> octvb2Tuples;
};

std::string serializeIntelCtl2CsvProfile(const IntelCtl2CsvProfile &profile);
int parseIntelCtl2CsvProfile(const std::string &csv, IntelCtl2CsvProfile &out);

class IntelCtl2Controller {
public:
    static constexpr std::size_t kElfSizeof = 0x3c0u;
    static constexpr std::size_t kWidgetCount = 622u;

    explicit IntelCtl2Controller(const R8CoreTopology &topo,
                                 bool additionalFivrRails = false,
                                 bool isMaximus = false,
                                 bool isRkl = false,
                                 unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);

    S04aStatus onApplyVoltage(R8LowLevelBus &bus,
                              unsigned domainIndex,
                              IntelVoltageMode vmode,
                              const std::string &voltageMvText);

    S04aStatus onApplyRing(R8LowLevelBus &bus,
                           R8VrmController *vrm,
                           bool manualVcoreMode,
                           std::uint32_t currentVcoreMv,
                           const std::string &ringRatioText);

    S04aStatus onSaveProfile(R8ProfileStore &store,
                             const std::string &path,
                             const IntelCtl2CsvProfile &profile);

    S04aStatus onLoadProfile(R8LowLevelBus &bus,
                             R8ProfileStore &store,
                             const std::string &path,
                             IntelCtl2CsvProfile &loadedOut);

private:
    R8CoreTopology topo_;
    bool additionalFivrRails_ = false;
    bool isMaximus_ = false;
    bool isRkl_ = false;
    unsigned maxOcmbPolls_ = kDefaultOcmbMaxPolls;
};

// 6.2 intel_ctl3 (C1@0x5d2240, sizeof=0x4e8, Arrow Lake, CSV .pro + OCTVB_ARL + Q05)
const std::vector<const char *> &intelCtl3VoltageDomains(R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

struct IntelCtl3CsvProfile {
    IntelCtl2CsvProfile base;
    std::uint32_t ringOcmb210Dword = 0u;               // full 32-bit OCMB 0x80000210 (4 MSB-first bytes in CSV)
    std::uint32_t tvbOcmb018Dword = 0u;                // full 32-bit OCMB 0x80000018 (4 MSB-first bytes in CSV)
    std::vector<double> perCoreGranularMinusMhz;
    std::array<double, 7> vLimitsMv{};                 // PCore, GT, Ring, SA, MemSS, NGU, ECore
    std::array<std::uint8_t, 5> subDomainRatios{};     // convenience low bytes for domains 0x411..0x811
    std::array<std::uint32_t, 5> subDomainOcmbDwords{};// full 32-bit OCMB 0x410..0x810 words (4 MSB-first bytes each)
    OctvbNvlData octvbArl;
};

std::string serializeIntelCtl3CsvProfile(const IntelCtl3CsvProfile &profile);
int parseIntelCtl3CsvProfile(const std::string &csv, IntelCtl3CsvProfile &out);

class IntelCtl3Controller {
public:
    static constexpr std::size_t kElfSizeof = 0x4e8u;
    static constexpr std::size_t kWidgetCount = 672u;

    explicit IntelCtl3Controller(const R8CoreTopology &topo,
                                 std::uint64_t mchbarBase = 0xfed10000ULL,
                                 unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);

    // PB1 (0x5e2d80): ARL-specific voltage apply (no NVL 0x80000033 offset opcode)
    S04aStatus onApplyVoltage(R8LowLevelBus &bus,
                              unsigned domainIndex,
                              IntelVoltageMode vmode,
                              const std::string &voltageMvText,
                              R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // PB10: Toggle Dynamic Mem
    S04aStatus onToggleDynamicMem(R8DynamicFreqControl &dynFreq);

    // PB14: XOC -> arl_xoc
    S04aStatus onXocClicked() const;

    // PB15: Apply VLimit (exact ARL hardware domains {0 per-core, 1, 2, 4, 6, 7})
    S04aStatus onApplyVLimits(R8LowLevelBus &bus,
                              const std::array<std::uint32_t, 7> &vLimitsMv);

    // PB16 (0x5e5ab0): Apply MemSS -- Q05 CRITICAL FIX (0x80000610/0x80000611 vs 0x610/0x611)!
    S04aStatus onApplyMemss(R8LowLevelBus &bus,
                            const std::string &ratioText,
                            R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // PB17: Apply NGU (ARL path -> Q10 base+offset MMIO)
    S04aStatus onApplyNgu(R8LowLevelBus &bus,
                          const std::string &ratioText,
                          R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // PB20 (0x5e1250): 9B no-op stub
    S04aStatus onPushButton20NoOp() const;

    // PB11 / PB12: ARL CSV .pro Save/Load + OCTVB_ARL + Q05 sub-domain RUN_BUSY fix
    S04aStatus onSaveProfile(R8ProfileStore &store,
                             const std::string &path,
                             const IntelCtl3CsvProfile &profile);
    S04aStatus onLoadProfile(R8LowLevelBus &bus,
                             R8ProfileStore &store,
                             const std::string &path,
                             IntelCtl3CsvProfile &loadedOut,
                             R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    bool dynamicMemOn() const { return dynamicMemOn_; }

private:
    R8CoreTopology topo_;
    std::uint64_t mchbarBase_ = 0xfed10000ULL;
    unsigned maxOcmbPolls_ = kDefaultOcmbMaxPolls;
    bool dynamicMemOn_ = false;
};

// 6.3 intel_ctl5 (C1@0x5f5a00, sizeof=0x3f8, Granite Rapids-SP, 192 settings, 0x7aa binary .pro)
enum class GnrSettingTransport {
    Msr,
    Ocmb,
    Mmio64,
    PciConfig32
};

enum class GnrTpmiGroup {
    None = 0,
    Ufs = 1,       // *(cfg+0xe0) across compute & IO dies
    Rapl = 2,      // *(cfg+0xa8)
    Pmax = 3,      // *(cfg+0x110) across dies 0..1
    Prochot = 4,   // *(cfg+0x188)
    Sst = 5        // *(cfg+0x128) across compute & IO dies
};

struct GnrTpmiLayout {
    std::uint8_t pciBus = 0x1eu;
    std::uint8_t pciDev = 0x1eu;
    std::uint8_t pciFunc = 0x02u;
    std::uint64_t tpmiBarBase = 0xfed10000ULL;
    std::uint64_t ufsBaseOffset = 0x0000u;
    std::array<std::uint64_t, 3> ufsComputeDieOffsets{{0x0000u, 0x1000u, 0x2000u}};
    std::array<std::uint64_t, 2> ufsIoDieOffsets{{0x3000u, 0x4000u}};
    std::uint64_t raplBaseOffset = 0x10000u;
    std::uint64_t pmaxBaseOffset = 0x20000u;
    std::array<std::uint64_t, 2> pmaxDieOffsets{{0x0000u, 0x1000u}};
    std::uint64_t prochotBaseOffset = 0x30000u;
    std::uint64_t sstBaseOffset = 0x40000u;
    std::array<std::uint64_t, 3> sstComputeDieOffsets{{0x0000u, 0x1000u, 0x2000u}};
    std::array<std::uint64_t, 2> sstIoDieOffsets{{0x3000u, 0x4000u}};
    unsigned computeDieCount = 3u;
    unsigned ioDieCount = 2u;
};

struct IntelCtl5SettingEntry {
    unsigned index;
    const char *name;
    GnrSettingTransport transport;
    std::uint32_t address; // MSR, OCMB cmd, TPMI register offset, or PCI reg offset
    unsigned bitLo;
    unsigned bitHi;
    GnrTpmiGroup tpmiGroup;
};

struct GnrFabricApplyRequest {
    std::array<unsigned, 3> cuMin{};
    std::array<unsigned, 3> cuMax{};
    std::array<bool, 3> cuApplyMax{};
    std::array<bool, 3> cuApplyMin{};
    std::array<unsigned, 2> ioMin{};
    std::array<unsigned, 2> ioMax{};
    std::array<bool, 2> ioApplyMax{};
    std::array<bool, 2> ioApplyMin{};
    bool applyVoltageRule = true;
};

struct GnrRefreshSnapshot {
    int error = 0;
    std::array<std::uint8_t, 8> trlRatios{};
    std::array<std::uint8_t, 8> trlCounts{};
    std::array<unsigned, 3> cuMinFclk{};
    std::array<unsigned, 3> cuMaxFclk{};
    std::array<unsigned, 2> ioMinFclk{};
    std::array<unsigned, 2> ioMaxFclk{};
};

const std::vector<const char *> &intelCtl5VoltageDomains(); // 10 GNR-SP voltage domains
const std::vector<IntelCtl5SettingEntry> &intelCtl5Domain2Catalog(); // Full 192 GNR-SP settings from ELF (0x00..0xbf)!

struct IntelCtl5BinaryProfile {
    float cpuBclkMhz = 100.0f;
    float socBclkMhz = 100.0f;
    std::uint8_t flags = 0u;
    std::array<std::uint8_t, kMaxProfileCores> perCoreRatios{};
    std::array<std::uint16_t, kMaxProfileCores> perCoreVoltagesMv{};
    std::array<std::uint8_t, 8> trlRatios{};
    std::array<std::uint8_t, 8> trlCounts{};
    std::uint32_t ocmbDomain210 = 0u;
    std::uint32_t ocmbDomain410 = 0u;
    std::uint32_t ocmbDomain710 = 0u;
    std::uint32_t ocmbDomain810 = 0u;
    std::uint32_t ocmbDomain910 = 0u;
    std::uint32_t ocmb0018 = 0u;
    std::array<std::int16_t, kMaxVfPointsPerCore> coreVfOffsets{};
    std::array<std::int16_t, kMaxVfPointsPerCore> ringVfOffsets{};
    std::uint8_t ufsCu0Min = 0u;
    std::uint8_t ufsCu0Max = 0u;
    std::uint8_t ufsCu1Min = 0u;
    std::uint8_t ufsCu1Max = 0u;
    std::uint8_t ufsCu2Min = 0u;
    std::uint8_t ufsCu2Max = 0u;
    std::array<OctvbPointPair, 8> octvb2Tuples{};
};

std::vector<std::uint8_t> serializeIntelCtl5Profile(const IntelCtl5BinaryProfile &profile);
ProfileDecodeResult deserializeIntelCtl5Profile(const std::vector<std::uint8_t> &bytes,
                                                IntelCtl5BinaryProfile &out,
                                                R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

class IntelCtl5Controller {
public:
    static constexpr std::size_t kElfSizeof = 0x3f8u;

    explicit IntelCtl5Controller(const R8CoreTopology &topo,
                                 std::uint64_t tpmiMmioBase = 0xfed10000ULL,
                                 unsigned maxOcmbPolls = kDefaultOcmbMaxPolls);

    // PB1 (0x600980): GNR-SP voltage apply (tile physId<<13, trunc VID, bounded 0x04/0x12 retry, Ring UFS restore)
    S04aStatus onApplyVoltage(R8LowLevelBus &bus,
                              unsigned domainIndex,
                              IntelVoltageMode vmode,
                              const std::string &voltageMvText,
                              R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // refresh (0x5f19a0): TRL 0x1ad/0x1ae + 3 compute dies + 2 IO dies UFS
    GnrRefreshSnapshot refresh(R8LowLevelBus &bus);

    // apply_fabric_clicked (0x5fde50): 3 compute dies + 2 IO dies UFS + per-CU Ring OCMB 0x80000210/11
    S04aStatus onApplyFabric(R8LowLevelBus &bus,
                             const GnrFabricApplyRequest &req,
                             R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // PB4 (0x603090): 192-item GNR-SP TPMI/MMIO/PCI/MSR setting write
    S04aStatus onWriteSetting(R8LowLevelBus &bus,
                              unsigned settingIndex,
                              const std::string &valueText,
                              R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    void setTpmiLayout(const GnrTpmiLayout &layout) { tpmiLayout_ = layout; }
    const GnrTpmiLayout &tpmiLayout() const { return tpmiLayout_; }

    // water_preset_clicked (0x5fcbe0): "698" (128) & "696" (116) ONLY (no 674/676/678)
    IntelCtl6WaterPresetResult onWaterPreset(R8LowLevelBus &bus,
                                             const R8PlatformEnv &env);

    // PB11 / PB12 (0x609520 / 0x60b930): exact 0x7aa binary .pro (Q18 guard!)
    S04aStatus onSaveProfile(R8ProfileStore &store,
                             const std::string &path,
                             const IntelCtl5BinaryProfile &profile);
    S04aStatus onLoadProfile(R8LowLevelBus &bus,
                             R8ProfileStore &store,
                             const std::string &path,
                             IntelCtl5BinaryProfile &loadedOut,
                             R84S04aMode mode = R84S04aMode::SafeHardwareWrite);

    // on_xoc_clicked (0x5ef3a0) -> gnr_xoc + xoc_set->refresh connection; PB14 -> 5B no-op
    S04aStatus onXocClicked() const;
    S04aStatus onPushButton14NoOp() const;
    GnrVidTableModel buildVidTable() const;

    IntelCtlLeftState &leftPanel() { return left_; }
    const IntelCtlLeftState &leftPanel() const { return left_; }
    SpecificCoreWidgetModel &coreWidget() { return coresWidget_; }
    const SpecificCoreWidgetModel &coreWidget() const { return coresWidget_; }

private:
    R8CoreTopology topo_;
    std::uint64_t tpmiMmioBase_ = 0xfed10000ULL;
    unsigned maxOcmbPolls_ = kDefaultOcmbMaxPolls;
    GnrTpmiLayout tpmiLayout_;
    IntelCtlLeftState left_;
    SpecificCoreWidgetModel coresWidget_;
};

} // namespace r84_s04a
} // namespace core
} // namespace octool
