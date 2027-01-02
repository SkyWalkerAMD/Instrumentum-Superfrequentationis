// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel.h"
#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace octool { namespace core {

// Explicit dual-mode execution contract separating faithful Linux ELF bug/quirk
// replay from safe live hardware writes.
enum class R8IntelExecutionMode {
    FaithfulElfReplay,
    SafeHardwareWrite
};

struct R8IntelPartialItem {
    const char *id;
    const char *platform;
    const char *group;
    const char *provenance;
    bool windowsPeVerified;
};

// Authoritative 117-item partial catalog (W790: 1, W890: 11, Z790: 105),
// matching docs/validation/r7-coverage.json semantic item IDs 1:1.
const std::vector<R8IntelPartialItem> &r8IntelPartialCatalog();

// Modular offline capture registry hook for board_panel_registry.h (matches
// board_panel.cpp::findR8PanelAction using RegistryFn = PanelActionTable (*)()).
PanelActionTable r8IntelGapsActions();

// ===========================================================================
// 1. W790 (w790_mb/pushButton -- 1 partial)
// ===========================================================================

struct W790EcEncodeResult {
    int error = 0;
    std::uint8_t smbusAddr = 0x22;
    std::uint8_t command = 0;
    int baseMv = 0;
    std::uint32_t parsedMv = 0;
    std::uint8_t wireByte = 0;
    int decodedBackMv = 0;
    bool polarityFlipHazard = false;
};

W790EcEncodeResult encodeW790BoardEcRail(unsigned railIndex,
                                         const std::string &text,
                                         R8IntelExecutionMode mode);

struct W790FirstApplyEdits {
    std::string lineEdit;   // VCore_1.8V_In (vrm152c 0xbe p0)
    std::string lineEdit_2; // FIVRA_1.8V_In (vrm152c 0xbe p1)
    std::string lineEdit_3; // FAON_1.0v_In  (vrm1528 0xbc p0)
    std::string lineEdit_4; // EHV_1.8v_In   (vrm1528 0xbc p1)
    std::string lineEdit_5; // MC_VCCD       (vrm1310 0xc4 p0x20 w0x4c ramp)
    std::string lineEdit_6; // PCH_V082      (EC SMBus 0x22:0x01, base 820)
    std::string lineEdit_7; // PCH_V105      (EC SMBus 0x22:0x02, base 1050)
    std::string lineEdit_8; // VNN Main      (EC SMBus 0x22:0x03, base 1020)
};

// Tracks persistent QLineEdit text residue across repeated pushButton clicks
// (w790_mb::on_pushButton_clicked never clears any edit box).
struct W790FirstApplyState {
    std::array<std::string, 8> retainedText;
    unsigned clickCount = 0;
};

struct W790LabelReading {
    std::string control;
    std::string name;
    int value = 0;
    std::string display;
    bool available = true;
};

struct W790RefreshResult {
    int error = 0;
    int resumeError = 0;
    bool ecGateLeaked = false;
    bool mcVccdPresent = true;
    int abortedAtReadIndex = -1; // 0..15 if aborted during Phase 1 reads
    std::size_t hardwareReadsCompleted = 0;
    bool clocksUpdated = false;
    std::string d1_5Display;
    std::string d1_6Display;
    std::size_t labelsUpdated = 0;
    std::vector<W790LabelReading> labels; // 16 labels in exact Phase 3 order
};

struct W790FirstApplyResult {
    int error = 0;
    int resumeError = 0;
    bool ecGateLeaked = false;
    bool dialogShown = false;
    std::string dialogTitle;
    std::string dialogBody;
    std::vector<std::string> committedControls;
    std::vector<std::string> residueReappliedControls;
    std::vector<std::int32_t> mcVccdRampSteps;
    std::vector<std::string> polarityFlipWarnings;
    std::vector<std::string> wireLog;
    W790RefreshResult refreshResult;
};

W790RefreshResult executeW790Refresh(R8EcTransport &ec,
                                     R8SmbusI2cTransport &smbus,
                                     R8IntelExecutionMode mode);

W790FirstApplyResult executeW790FirstApply(R8EcTransport &ec,
                                           R8SmbusI2cTransport &smbus,
                                           W790FirstApplyState &state,
                                           const W790FirstApplyEdits &edits,
                                           R8IntelExecutionMode mode);

// ===========================================================================
// 2. W890 (w890_mb -- 11 partials)
// ===========================================================================

struct W890EcRailSpec {
    const char *partialId;
    const char *control;
    const char *labelControl;
    const char *name;
    int baseMv;
    std::uint32_t maxClampMv;
    std::uint32_t safeMinMv; // baseMv - 1270 (floored at 0)
    std::uint8_t smbusAddr;
    std::uint8_t command;
};

const std::array<W890EcRailSpec, 5> &w890EcRailSpecs();

struct W890EcEncodeResult {
    int error = 0;
    std::uint8_t smbusAddr = 0;
    std::uint8_t command = 0;
    int baseMv = 0;
    std::uint32_t parsedMv = 0;
    std::uint32_t clampedMv = 0;
    std::uint8_t wireByte = 0;
    int decodedBackMv = 0;
    bool clampedUpper = false;
    bool wrapHazard = false;
};

W890EcEncodeResult encodeW890BoardEcRail(unsigned railIndex,
                                         const std::string &text,
                                         R8IntelExecutionMode mode);

struct W890HiddenClockControl {
    const char *partialId = nullptr;
    const char *control = nullptr;
    const char *kind = nullptr;
    bool visible = false;
    bool populatedByRefresh = false;
    const char *slotBehavior = nullptr;

    W890HiddenClockControl() = default;
    W890HiddenClockControl(const char *pid, const char *ctrl, const char *k,
                           bool vis, bool pop, const char *beh)
        : partialId(pid), control(ctrl), kind(k),
          visible(vis), populatedByRefresh(pop), slotBehavior(beh) {}
};

struct W890HiddenClockState {
    std::array<W890HiddenClockControl, 3> controls{};
    std::size_t clockReadsIssued = 0;
    std::size_t busOpsIssued = 0;
};

W890HiddenClockState queryW890HiddenClockControls();
int executeW890HiddenClockButtonNoOp(R8LowLevelBus *bus,
                                     R8EcTransport *ec,
                                     R8SmbusI2cTransport *smbus,
                                     std::size_t *busOpsOut = nullptr);

struct W890PrimaryApplyEdits {
    std::string lineEdit;    // 1.  VCore_1.8V_In (max 2800)
    std::string lineEdit_2;  // 2.  FIVRA_1.8V_In (max 2800)
    std::string lineEdit_3;  // 3.  FAON_1.0v_In  (max 1800)
    std::string lineEdit_4;  // 4.  EHV_1.8v_In   (max 2800)
    std::string lineEdit_5;  // 5.  MC_VCCD0      (max 1800)
    std::string lineEdit_9;  // 6.  MC_VCCD1      (max 1800)
    std::string lineEdit_6;  // 7.  PCH_V082      (max 1800, 0x22:0x02)
    std::string lineEdit_7;  // 8.  PCH_V105      (max 1800, 0x22:0x01)
    std::string lineEdit_8;  // 9.  VNN Main      (max 1800, 0x20:0x03)
    std::string lineEdit_10; // 10. CPU 3.3V      (max 4200, 0x20:0x02)
    std::string lineEdit_11; // 11. PCH_V18A      (max 2800, 0x20:0x01)
};

struct W890PrimaryApplyState {
    std::array<std::string, 11> retainedText;
    unsigned clickCount = 0;
};

struct W890LabelReading {
    std::string control;
    std::string name;
    int value = 0;
    std::string display;
};

struct W890RefreshResult {
    int error = 0;
    int resumeError = 0;
    bool ecGateLeaked = false;
    int abortedAtReadIndex = -1;
    std::size_t clockReadsIssued = 0; // always 0 on w890_mb
    std::size_t labelsUpdated = 0;
    std::vector<W890LabelReading> labels; // 19 labels (6V + 4LL + 4OCP + 5EC)
};

struct W890PrimaryApplyResult {
    int error = 0;
    int resumeError = 0;
    bool ecGateLeaked = false;
    bool dialogShown = false;
    std::string dialogTitle;
    std::string dialogBody;
    std::vector<std::string> committedControls;
    std::vector<std::string> residueReappliedControls;
    std::vector<std::string> wrapHazardControls;
    std::vector<std::string> wireLog;
    W890RefreshResult refreshResult;
};

W890RefreshResult executeW890Refresh(R8EcTransport &ec,
                                     R8SmbusI2cTransport &smbus,
                                     bool probeB4Present,
                                     R8IntelExecutionMode mode);

W890PrimaryApplyResult executeW890PrimaryApply(R8EcTransport &ec,
                                               R8SmbusI2cTransport &smbus,
                                               W890PrimaryApplyState &state,
                                               const W890PrimaryApplyEdits &edits,
                                               bool probeB4Present,
                                               R8IntelExecutionMode mode);

struct W890SecondaryApplyEdits {
    std::string lineEdit_12; // 1. VCore LL  (0xa0 ch1)
    std::string lineEdit_13; // 2. FIVRA LL  (0xa4/0xb0 ch2)
    std::string lineEdit_14; // 3. VCore OCP (0xa0 ch1)
    std::string lineEdit_15; // 4. FIVRA OCP (0xa4/0xb0 ch2)
    std::string lineEdit_20; // 5. FAON LL   (0xa4/0xb0 ch1)
    std::string lineEdit_21; // 6. EHV LL    (0xa8/0xb4 ch1)
    std::string lineEdit_22; // 7. FAON OCP  (0xa4/0xb0 ch1)
    std::string lineEdit_23; // 8. EHV OCP   (0xa8/0xb4 ch1)
};

struct W890SecondaryApplyResult {
    int error = 0;
    int resumeError = 0;
    bool ecGateLeaked = false;
    bool dialogShown = false;
    std::string dialogTitle;
    std::string dialogBody;
    std::vector<std::string> committedControls;
    std::vector<std::string> wireLog;
    W890RefreshResult refreshResult;
};

W890SecondaryApplyResult executeW890SecondaryApply(R8EcTransport &ec,
                                                   R8SmbusI2cTransport &smbus,
                                                   const W890SecondaryApplyEdits &edits,
                                                   bool probeB4Present,
                                                   R8IntelExecutionMode mode);

struct W890DisOcpWireStep {
    std::string phase; // "disoc" or "disoc2"
    std::string op;    // "stopec", "startec", "write-byte", "write-word", "write-block"
    std::uint8_t address = 0;
    std::uint8_t command = 0;
    std::uint16_t value = 0;
    std::vector<std::uint8_t> block;
};

struct W890DisOcpResult {
    int error = 0;
    int resumeError = 0;
    bool dialogShown = false;   // always false
    bool refreshCalled = false; // always false
    bool touchedNonVcoreControllers = false; // always false (only +0x30 @ 0xa0)
    bool page0Reg46Written = false;
    bool page1Reg46Written = false;
    std::vector<W890DisOcpWireStep> steps;
};

W890DisOcpResult executeW890DisOcp(R8EcTransport &ec,
                                   R8SmbusI2cTransport &smbus,
                                   R8IntelExecutionMode mode,
                                   bool safeCoverPage1Reg46 = true);

// ===========================================================================
// 3. Z790 intel_memtime::timings_adl (78 partials / 109 total rows)
// ===========================================================================

struct Z790TimingsAdlRowSpec {
    unsigned rowIndex;       // 0..108
    bool isR7Partial;        // true for 78 unmatched rows ({0..8, 10..35, 66..108})
    unsigned section;        // 0..6 (group sizes: 6, 8, 22, 4, 26, 11, 32)
    const char *label;
    std::uint32_t bank0Offset;
    bool fixedOffset;        // true for rows 77..108 (never adds bankDelta)
    bool absoluteMmio;       // true for Row 2 tRCD WR (0xfedce000 / 0xfedde000)
    unsigned bitLo;
    unsigned bitHi;
    unsigned displayBias;    // 1 for Row 5 CMD Rate, 0 otherwise
};

const std::vector<Z790TimingsAdlRowSpec> &z790TimingsAdlRows();

struct Z790TimingsAdlConfig {
    bool isAdl = true;
    bool isArl = false;
    bool isDdr5 = true;
    std::string ddr5TailText;
    std::string ddr4ModeReg0;
    std::string ddr4ModeReg1;
    std::string ddr4MiscTable;
    int initialScrollV = 0;
    int initialScrollH = 0;
};

struct Z790TimingsAdlResult {
    int error = 0;
    std::uint64_t mchbar = 0xfed10000ULL;
    std::uint16_t pciDeviceMatched = 0;
    unsigned selectedBank = 0;    // 0 or 1
    std::uint32_t bankDelta = 0;  // 0x00000 or 0x10000
    std::size_t probeReads = 0;
    std::size_t totalMmioReads = 0;
    bool trcdWrFallbackUsed = false;
    bool trtpLegacyBugActive = false;
    std::uint32_t trtpLegacyAliasValue = 0;
    std::uint32_t trtpCorrectedValue = 0;
    int savedScrollV = 0;
    int savedScrollH = 0;
    int restoredScrollV = 0;
    int restoredScrollH = 0;
    std::vector<std::uint64_t> values; // size 109 on success
    std::string formattedText;
};

std::string formatZ790TimingsAdlText(const std::vector<std::uint64_t> &values,
                                     bool isDdr5,
                                     const std::string &ddr5Tail,
                                     const std::string &ddr4Mr0,
                                     const std::string &ddr4Mr1,
                                     const std::string &ddr4Misc);

Z790TimingsAdlResult executeZ790TimingsAdl(R8LowLevelBus &bus,
                                           const Z790TimingsAdlConfig &config,
                                           R8IntelExecutionMode mode);

// ===========================================================================
// 4. Z790 adl_timings (2 partials: numeric-editor, windows-report)
// ===========================================================================

struct Z790AdlTimingDescriptor {
    unsigned ordinal; // 0..43
    const char *label;
    std::uint8_t ocmbIndex;
    unsigned bitLo;
    unsigned bitHi;
    unsigned displayBias; // 1 for ordinal 4 CMD Rate
    bool storedInDeadNamesVector; // false for 33, 34, 35
    bool isRtl;                   // true for 36..43 (idx 13, 14 -> no target=0 broadcast)
};

const std::vector<Z790AdlTimingDescriptor> &z790AdlTimingsDescriptors();
const std::vector<const char *> &z790AdlTimingsDeadStoredNames(); // size 41

struct Z790AdlTimingsDeadNamesProof {
    std::size_t storedNameCount = 41;
    std::size_t descriptorCount = 44;
    std::size_t elfReadReferences = 0;
    bool namesVectorIsWriteOnlyDead = true;
    std::array<unsigned, 3> omittedOrdinals{{33u, 34u, 35u}};
};

Z790AdlTimingsDeadNamesProof z790AdlTimingsDeadNamesProof();

struct Z790AdlTimingsWindowsBoundary {
    std::string edition;
    bool windowsPeFormatterVerified = false;
    bool toolExePresent = false;
    std::uint64_t linuxRefreshVa = 0x6c61b0ULL;
    std::uint64_t linuxPublishSiteVa = 0x6c6a72ULL;
    std::uint64_t archivedPeRefreshRva = 0x50cf70ULL;
    std::uint64_t archivedPePublishSiteRva = 0x50d2e8ULL;
    std::uint64_t archivedPeComboSlotRva = 0x50be00ULL;
    std::string archivedEvidenceSources;
};

Z790AdlTimingsWindowsBoundary z790AdlTimingsWindowsBoundary();

struct Z790AdlTimingsEditRequest {
    std::string ordinalText;
    std::string valueText;
    unsigned channelSlot = 0; // 0..3 -> target {1, 3, 2, 4}
    std::vector<std::uint8_t> channelTargets{{1, 3, 2, 4}};
    unsigned sagvCount = 1;
    unsigned maxOcmbPolls = 10000;
};

struct Z790AdlTimingsOcmbOp {
    std::uint8_t ocmbIndex = 0;
    std::uint8_t target = 0;
    std::uint8_t sagv = 0;
    std::uint32_t writtenValue = 0;
};

struct Z790AdlTimingsEditResult {
    int error = 0;
    bool outOfRangeTriggered = false;
    bool cmdRateBugReproduced = false;
    bool cmdRateBugFixed = false;
    bool broadcastTargetZeroIssued = false;
    bool dialogShown = false;
    bool refreshTriggered = false;
    std::string dialogTitle;
    std::string dialogBody;
    std::uint32_t writtenFieldValue = 0;
    std::vector<Z790AdlTimingsOcmbOp> ocmbWrites;
};

Z790AdlTimingsEditResult executeZ790AdlTimingsEdit(R8LowLevelBus &bus,
                                                   const Z790AdlTimingsEditRequest &req,
                                                   R8IntelExecutionMode mode);

std::string formatZ790AdlTimingsReport(R8LowLevelBus &bus,
                                       std::uint8_t target,
                                       unsigned maxOcmbPolls = 10000,
                                       int *errorOut = nullptr);

std::string saveZ790AdlMemProfileCsv(R8LowLevelBus &bus,
                                     const std::array<bool, 4> &chPresent,
                                     unsigned maxOcmbPolls = 10000,
                                     int *errorOut = nullptr);

int loadZ790AdlMemProfileCsv(R8LowLevelBus &bus,
                             const std::string &csv,
                             unsigned sagvCount,
                             R8IntelExecutionMode mode,
                             unsigned maxOcmbPolls = 10000,
                             std::size_t *writesOut = nullptr);

// ===========================================================================
// 5. Z790 intel_ctl (14 buttons + 29 domain_2 cases incl. 11 partials)
// ===========================================================================

enum class Z790IntelCtlButton {
    PushButton1  = 1,  // Apply Voltage
    PushButton2  = 2,  // Apply Ratios
    PushButton3  = 3,  // Maxout All Limits
    PushButton4  = 4,  // Write (29-way domain_2)
    PushButton5  = 5,  // Apply Core
    PushButton6  = 6,  // Apply Ring
    PushButton7  = 7,  // Apply BCLK
    PushButton8  = 8,  // Apply (Per-Core Matrix)
    PushButton9  = 9,  // XOC
    PushButton10 = 10, // Toggle Dynamic Mem
    PushButton11 = 11, // Save Profile (16-row profile.pro)
    PushButton12 = 12, // Load Profile (16-row profile.pro)
    PushButton13 = 13, // Synch All Overrides
    PushButton14 = 14  // Loop Boost Curve
};

enum class Z790VoltageMode {
    Adaptive,
    Manual,
    Offset
};

const std::vector<const char *> &z790IntelCtlDomain2Names(); // 29 exact strings
const std::vector<const char *> &z790IntelCtlVoltageDomains(bool hasAdditionalFivrRails); // 6 vs 10
bool z790IntelCtlDomain2ShowsAuxCoreEdit(unsigned domain2Index); // true ONLY for index 5

struct Z790IntelCtlPlatformState {
    bool hasAdditionalFivrRails = false;
    bool isMaximus = false;
    bool isAdl = true;
    bool isRkl = false;
    bool isArlOrNvl = false;
    bool hwpEn = true;
    unsigned physCores = 8;
    unsigned pCores = 4;
    unsigned eCores = 4;
    unsigned logicalCores = 12;
    bool syncLockChecked = false; // checkBox_2
    bool dynMemToggle = false;    // [this+0x2f8]
    bool boostLoopRunning = true; // [this+0x2f9]
    std::uint32_t cachedAvxOffset = 0;
    std::uint32_t currentVcoreMv = 1350;
    double currentFd0Mhz = 100.0;
    double currentFd1Mhz = 100.0;
    unsigned maxOcmbPolls = 10000;
    std::array<bool, 24> overrideChecked{};
};

struct Z790IntelCtlDomain2Request {
    unsigned domain2Index = 0; // 0..28
    std::string valueText;
    std::string auxCoreEditText; // lineEdit_75 (case 5 only)
};

struct Z790IntelCtlDomain2Result {
    int error = 0;
    unsigned domain2Index = 0;
    std::string settingName;
    bool dialogShown = false;
    bool refreshCalled = false; // always false on pushButton_4
    std::string dialogTitle;
    std::string dialogBody;
    bool tauPl2WindowBugReproduced = false;
    bool tauPl1WindowFixed = false;
    bool tvbClippingInvertedPolarity = false;
    bool tvbVOptDualToggleTriggered = false;
    std::vector<std::string> opsLog;
};

Z790IntelCtlDomain2Result executeZ790IntelCtlDomain2(R8LowLevelBus &bus,
                                                     const Z790IntelCtlPlatformState &plat,
                                                     const Z790IntelCtlDomain2Request &req,
                                                     R8IntelExecutionMode mode);

struct Z790IntelCtlProfileData {
    std::array<double, 8> pCoreRatios{};    // Row 0
    std::array<double, 8> pCoreCounts{};    // Row 1
    std::array<double, 8> eCoreRatios{};    // Row 2
    std::array<double, 8> eCoreCounts{};    // Row 3
    double bclkMhz = 100.0;                 // Row 4[0]
    double pcieMhz = 100.0;                 // Row 4[1]
    std::vector<double> perCoreRatios;      // Row 5
    std::vector<double> perCoreVoltagesMv;  // Row 6
    std::vector<double> perCoreOverrides;   // Row 7
    std::vector<double> perCoreOffsetsMv;   // Row 8
    double syncLockFlag = 0.0;              // Row 9[0]
    std::array<double, 2> cacheRatio620{};  // Row 10: [max, min]
    std::array<double, 2> ringOcmb210{};    // Row 11: [lo16, hi16]
    std::array<double, 2> tvbOcmb018{};     // Row 12: [lo16, hi16]
    std::vector<double> coreVfOffsetsMv;    // Row 13
    std::vector<double> ringVfOffsetsMv;    // Row 14
    std::vector<std::array<double, 5>> octvbTuples; // Row 15 (flattened 5-tuples)
};

std::string serializeZ790IntelCtlProfileCsv(const Z790IntelCtlProfileData &profile);

struct Z790IntelCtlProfileLoadResult {
    int error = 0;
    bool outOfRangeTriggered = false;
    std::size_t outOfRangeRow = 0;
    bool row12ShiftBugReproduced = false;
    bool row12ShiftBugFixed = false;
    std::uint32_t row12WrittenEax = 0;
    unsigned octvbApplyPasses = 0;
    bool dialogShown = false;
    bool refreshCalled = false;
    std::string dialogTitle;
    std::string dialogBody;
    std::vector<std::string> opsLog;
};

Z790IntelCtlProfileLoadResult executeZ790IntelCtlLoadProfile(R8LowLevelBus &bus,
                                                             R8EcTransport *ec,
                                                             R8SmbusI2cTransport *smbus,
                                                             Z790IntelCtlPlatformState &plat,
                                                             const std::string &csv,
                                                             R8IntelExecutionMode mode);

struct Z790PerCoreRowInput {
    std::string ratioText;
    std::string voltageMvText;
    std::string offsetMvText;
    bool overrideChecked = false;
};

struct Z790IntelCtlButtonInputs {
    // PushButton1 (Apply Voltage)
    unsigned voltageDomainIndex = 0;
    Z790VoltageMode voltageMode = Z790VoltageMode::Adaptive;
    std::string voltageText;

    // PushButton2 (Apply Ratios)
    std::array<std::string, 8> pRatios;
    std::array<std::string, 8> pCounts;
    std::array<std::string, 8> eRatios;
    std::array<std::string, 8> eCounts;

    // PushButton4 (Write domain_2)
    Z790IntelCtlDomain2Request domain2Req;

    // PushButton5 (Apply Core)
    std::string pCoreTargetText; // d1_2
    std::string eCoreTargetText; // d1_3

    // PushButton6 (Apply Ring)
    std::string ringTargetText; // d1_4

    // PushButton7 (Apply BCLK)
    std::string bclkText; // d1_5
    std::string pcieText; // d1_6

    // PushButton8 (Per-Core Matrix)
    std::vector<Z790PerCoreRowInput> perCoreRows;

    // PushButton11 / PushButton12 (Save / Load Profile)
    bool simulateSaveOpenFailure = false;
    Z790IntelCtlProfileData profileToSave;
    std::string profileCsvToLoad;

    // PushButton14 (Loop Boost Curve)
    unsigned stopLoopAfterThreads = 0; // 0 = sweep all 1..logicalCores
};

struct Z790IntelCtlButtonResult {
    int error = 0;
    Z790IntelCtlButton button = Z790IntelCtlButton::PushButton1;
    bool dialogShown = false;
    bool refreshCalled = false;
    std::string dialogTitle;
    std::string dialogBody;
    std::string spawnedWindow; // "adl_xoc" for PushButton9
    bool quitOnCloseFlag = false;
    bool deleteOnCloseFlag = false;
    bool ringVcoreBumped = false;
    std::uint32_t ringBumpTargetMv = 0;
    bool ringVcoreRestored = false;
    bool bclkUsedInternalOcmb = false;
    bool bclkUsedExternalCg0xd2 = false;
    std::size_t bclkFd0RampSteps = 0;
    std::size_t bclkFd1RampSteps = 0;
    std::uint32_t dynMemWrittenVal = 0;
    std::string savedProfileCsv;
    Z790IntelCtlDomain2Result domain2Result;
    Z790IntelCtlProfileLoadResult loadProfileResult;
    std::vector<std::string> boostLoopLabels;
    std::vector<std::uint64_t> boostLoopPrimerCounts;
    std::vector<std::string> opsLog;
};

Z790IntelCtlButtonResult executeZ790IntelCtlButton(R8LowLevelBus &bus,
                                                   R8EcTransport *ec,
                                                   R8SmbusI2cTransport *smbus,
                                                   Z790IntelCtlPlatformState &plat,
                                                   Z790IntelCtlButton button,
                                                   const Z790IntelCtlButtonInputs &in,
                                                   R8IntelExecutionMode mode);

} }
