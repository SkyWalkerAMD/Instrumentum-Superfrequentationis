// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace octool { namespace core {

// Modular capture-registry hook for board_panel_registry.h (23 actions covering
// all 28 R8.4-S02a visible Board/VRM/Clamp/DOS/Fan/Extended-MB classes).
PanelActionTable r84S02aActions();

namespace s02a {

// ============================================================================
// 0. Common Execution Policy, Status, Class Catalog & Shared DAC Codec
// ============================================================================

enum class S02aExecMode {
    SafeHardwareWrite, // Default: fixes all documented LQ-* safety/bus/clamp/arbitration hazards
    FaithfulElfReplay  // Offline ELF capture parity ONLY; never used for live hardware writes
};

struct S02aStatus {
    int error = 0;         // 0 or negative errno (-EINVAL, -ERANGE, -ENODEV, -EIO, -ETIMEDOUT, -ECANCELED, -EPERM)
    int resumeError = 0;   // Non-zero if R8EcArbitrationGuard::release() failed (never masked)
    bool wouldExitProcess = false; // Witness for LQ-C1-01 (exit(0) on checkvrm()==0); never terminates process
    bool showsDialog = false;
    std::string dialogTitle;
    std::string dialogText;
    std::string detail;
    std::vector<std::string> quirksTriggered;

    void addQuirk(const char *tag) {
        if (!tag) return;
        for (const auto &q : quirksTriggered) {
            if (q == tag) return;
        }
        quirksTriggered.push_back(tag);
    }
};

struct S02aClassMeta {
    const char *name;
    const char *cluster;
    bool readOnly;
    bool modifiedInNewElf;
    const char *summary;
};

// Authoritative catalog of all 28 R8.4-S02a classes.
const std::vector<S02aClassMeta> &s02aClassCatalog();

// 11 MainWindow launch slots mapped to S02a panels.
enum class S02aMainWindowSlot {
    Asp1405_1400,
    DosItems,
    VLatch,
    AdlMb,
    FanControl,
    HeavyDos,
    Vrm,
    VClamp,
    Am5Mb2,
    VarEdc,
    RingDos
};

struct S02aLaunchContext {
    bool isAmd = false;
    bool isAdl = false;
    bool isArl = false;
    bool isNvl = false;
    bool isGnr = false;
    bool isStrixHalo = false;
    bool isTr5Es = false;
    bool isShimada = false;
    bool isAywOc = false;
    int checkVrmCode = 0;
    std::string mobo;
    bool mbSmb20Present = false;
    bool ecSmbC0Present = false;
    bool ecSmb48Present = false;
    bool ecSmb4cPresent = false;
    bool ecSmbAm5Present = false;
    bool sioVendorA3 = false;
};

struct S02aLaunchDecision {
    int error = 0;
    bool allowed = false;
    bool readOnly = false;
    std::vector<std::string> spawnedClasses;
    std::string dialogTitle;
    std::string dialogText;
    std::string detail;
};

S02aLaunchDecision resolveS02aLaunch(S02aMainWindowSlot slot, const S02aLaunchContext &ctx);

// 7-bit sign-magnitude motherboard DAC codec (Clusters 5 & 6).
struct DacRailSpec {
    std::uint8_t address = 0;
    std::uint8_t command = 0;
    int baseMv = 0;
    int minMv = 0;         // Safe-Mode lower clamp (>= baseMv - 127 * stepMv)
    int maxMv = 0;         // Safe-Mode upper clamp (<= baseMv + 127 * stepMv)
    bool invertedSign = false; // false: bit7=1 negative; true: bit7=1 positive (nvl_tuners, adl_mb non-MAXIMUS V1P8)
    int stepMv = 10;       // 10 for voltage DACs, 1 for nvl_tuners VBoost
};

int decodeDacRailMv(std::uint8_t raw, const DacRailSpec &spec);
int encodeDacRailMv(int targetMv, const DacRailSpec &spec, S02aExecMode mode,
                    std::uint8_t &outRaw, S02aStatus *status = nullptr);

// Virtual register contract used on mockable R8VrmController instances for
// unified S02a telemetry and tuning operations.
namespace VrmReg {
static constexpr std::uint16_t kTelemetryVin  = 0x0088u;
static constexpr std::uint16_t kTelemetryIin  = 0x0089u;
static constexpr std::uint16_t kTelemetryVout = 0x008bu;
static constexpr std::uint16_t kTelemetryIout = 0x008cu;
static constexpr std::uint16_t kTelemetryTemp = 0x008du;
static constexpr std::uint16_t kTelemetryPout = 0x0096u;
static constexpr std::uint16_t kTelemetryPin  = 0x0097u;

static constexpr std::uint16_t kTargetVcore   = 0x0021u;
static constexpr std::uint16_t kVMax          = 0x0024u;
static constexpr std::uint16_t kVMin          = 0x002bu;
static constexpr std::uint16_t kVOffset       = 0x0022u;
static constexpr std::uint16_t kLoadline      = 0x00e0u;
static constexpr std::uint16_t kOcpLimit      = 0x00e1u;
static constexpr std::uint16_t kOcpWarn       = 0x00e2u;
static constexpr std::uint16_t kMfrIoutScale  = 0x0101u;
static constexpr std::uint16_t kMfrTempScale  = 0x0201u;
static constexpr std::uint16_t kMfrSlewRate   = 0x0501u;
static constexpr std::uint16_t kMfrGamerLl    = 0x0701u;
} // namespace VrmReg

// ============================================================================
// 1. Cluster 1 -- Raw VRM Monitoring Family (10 Classes, Strictly Read-Only)
//    vrmread, vrm1_Reader_Thread, vrmread_am5, am5vrm_Reader_Thread,
//    vrmread_free, vrm_free_Reader_Thread, vrm_free_Reader_Thread2,
//    vrmread_free_ecram, vrm_free_ecram_Reader_Thread, vrmzenith
//    + ADL_VRM_ECRAM, VRM_ECRAM
// ============================================================================

struct VrmTelemetrySample {
    std::string name;
    double voutMv = 0.0;
    double ioutA  = 0.0;
    double poutW  = 0.0;
    double tempC  = 0.0;
    double vinMv  = 0.0;
    double iinA   = 0.0;
    double pinW   = 0.0;
    bool hasInputMetrics = true;   // false for vrmread_free_ecram
    bool syntheticInput  = false;  // true for ADL_VRM_ECRAM (Vin=12000, Pin=P/0.9, Iin=Pin/12)
};

// Always rejects writes against any Cluster 1 read-only view with -EPERM.
S02aStatus rejectReadOnlyVrmWrite(const char *viewName);

// Formats the 7 (or 4) display strings with exact legacy suffixes (mv, A, w, C, mv, A, w).
// In FaithfulElfReplay, matches ELF std::showpoint 5-sig-fig (metrics 0..5) / 6-sig-fig (pinW).
std::vector<std::string> formatVrmTelemetryDisplay(
    const VrmTelemetrySample &sample,
    S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

// Companion helper ADL_VRM_ECRAM (EC[4,0]=(old&0xfc)|2, EC[4,2]=0, BE u16 + u8 Temp + synthetic input).
S02aStatus pollAdlVrmEcram(R8EcTransport &ec, VrmTelemetrySample &out);

// Read-only PMBus hint from W790 XDPE152C4 (0xbe Page 0 READ_IOUT/READ_POUT) used to
// disambiguate ASUS W790 EC Bank 4 8-bit truncation on BOTH iout_a and pout_w (mod 256).
struct W790EcramWrapHint {
    bool active = false;
    double pmbusIoutA = 0.0;
    double pmbusPoutW = 0.0;
};

// Companion helper VRM_ECRAM (EC[4,2]=railIndex, 4 BE u16 channels incl. 16-bit Temp 0x17..0x18).
// When asp2206PoutQuirk is true in SafeHardwareWrite, unwraps the 2-stage ASUS AM5 ASP2206 EC
// firmware bug on Bank 4 0x1d..0x1e ((m << 3) & 0xFF truncation) using V*I disambiguation;
// FaithfulElfReplay always preserves raw BE16 verbatim and records quirk "ASP2206-ECRAM-POUT-WRAP".
// When w790WrapHint.active is true on railIndex==0, unwraps ASUS W790 EC Bank 4 8-bit truncation
// on iout (0x19..0x1a) and pout (0x1d..0x1e) using direct PMBus 0xbe READ_IOUT/READ_POUT,
// recording quirk "W790-ECRAM-8BIT-WRAP" (SafeHardwareWrite unwraps; FaithfulElfReplay keeps raw BE16).
S02aStatus pollVrmEcramRail(R8EcTransport &ec, std::uint8_t railIndex,
                            const std::string &name, VrmTelemetrySample &out,
                            S02aExecMode mode = S02aExecMode::SafeHardwareWrite,
                            bool asp2206PoutQuirk = false,
                            const W790EcramWrapHint &w790WrapHint = W790EcramWrapHint());

// Multi-channel VRM_PARENT telemetry poll (supports 2-loop and 4-loop 0..3 + per-channel 7-metric ratios).
S02aStatus pollVrmFreeChannels(R8VrmController *const *controllers,
                               const std::uint8_t *loopIndices,
                               const std::string *names,
                               const double (*ratios)[7],
                               std::size_t count,
                               std::vector<VrmTelemetrySample> &out);

// Class 1 & 2: vrmread + vrm1_Reader_Thread (never exit(0), single timer, cooperative cancel).
class VrmReadView {
public:
    static constexpr std::uint32_t kPollIntervalMs = 1000u;

    S02aStatus init(int checkVrmCode, bool isAdl,
                    S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
    bool usesAdlEcram() const { return useAdlEcram_; }
    int vrmCode() const { return vrmCode_; }
    bool initialized() const { return initialized_; }
    unsigned timerCount() const { return timerCount_; }

    S02aStatus poll(R8EcTransport *ec, R8VrmController *vrm, VrmTelemetrySample &out);
    S02aStatus close(const std::atomic<bool> &workerFinished, R8Clock &clock,
                     std::uint32_t maxWaitUs = 100000u,
                     S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
    S02aStatus attemptWrite() const { return rejectReadOnlyVrmWrite("vrmread"); }

private:
    bool initialized_ = false;
    bool useAdlEcram_ = false;
    int vrmCode_ = 0;
    unsigned timerCount_ = 0;
};

// Class 3 & 4: vrmread_am5 + am5vrm_Reader_Thread (4 columns, 500 ms timer, exact disconnect fix).
class VrmReadAm5View {
public:
    static constexpr std::uint32_t kPollIntervalMs = 500u;

    S02aStatus init(int checkVrmCode,
                    R8SmbusI2cTransport *ecsmb,
                    R8SmbusI2cTransport *fchsmb,
                    R8SmbusI2cTransport *ecsmb2,
                    S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

    std::uint16_t vmiscModel() const { return vmiscModel_; }
    std::uint16_t vddioModel() const { return vddioModel_; }
    bool timerConnected() const { return timerConnected_; }

    S02aStatus poll(R8VrmController *primaryVrm,
                    R8VrmController *vmiscVrm,
                    R8VrmController *vddioVrm,
                    std::array<VrmTelemetrySample, 4> &out);
    S02aStatus close(S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
    S02aStatus attemptWrite() const { return rejectReadOnlyVrmWrite("vrmread_am5"); }

private:
    bool initialized_ = false;
    bool timerConnected_ = false;
    int vrmCode_ = 0;
    std::uint16_t vmiscModel_ = 0;
    std::uint16_t vddioModel_ = 0;
};

// Class 5, 6, 7: vrmread_free + vrm_free_Reader_Thread + vrm_free_Reader_Thread2.
// All channel config, ratios, addresses, and loop indices are strictly per-instance (fixes LQ-C1-05).
struct VrmFreeChannelSpec {
    std::uint16_t modelCode = 0;
    std::string name;
    std::uint8_t loopIndex = 0;    // 0..1 for Reader_Thread, 0..3 for Reader_Thread2
    std::uint8_t addressOverride = 0;
    std::array<double, 7> ratios{{1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0}};
};

class VrmReadFreeView {
public:
    static constexpr std::uint32_t kPollIntervalMs = 1000u;

    // 4 constructor overloads matching ELF 0xa3a610, 0xa3b230, 0xa3be00, 0xa3c9e0.
    static VrmReadFreeView fromAddrs(const std::vector<std::uint16_t> &models,
                                     const std::vector<std::string> &names,
                                     const std::vector<bool> &isLoop2,
                                     const std::vector<std::uint8_t> &addrs,
                                     const std::vector<std::array<double, 7> > &ratios);
    static VrmReadFreeView fromDefaultRatios(const std::vector<std::uint16_t> &models,
                                             const std::vector<std::string> &names,
                                             const std::vector<bool> &isLoop2);
    static VrmReadFreeView fromRatios2Loop(const std::vector<std::uint16_t> &models,
                                           const std::vector<std::string> &names,
                                           const std::vector<bool> &isLoop2,
                                           const std::vector<std::array<double, 7> > &ratios);
    static VrmReadFreeView fromRatios4Loop(const std::vector<std::uint16_t> &models,
                                           const std::vector<std::string> &names,
                                           const std::vector<std::uint8_t> &loopIndices,
                                           const std::vector<std::array<double, 7> > &ratios);

    bool uses4LoopThread() const { return uses4Loop_; }
    const std::vector<VrmFreeChannelSpec> &channels() const { return channels_; }

    S02aStatus poll(const std::vector<R8VrmController *> &controllers,
                    std::vector<VrmTelemetrySample> &out) const;
    S02aStatus attemptWrite() const { return rejectReadOnlyVrmWrite("vrmread_free"); }

private:
    bool uses4Loop_ = false;
    std::vector<VrmFreeChannelSpec> channels_;
};

// Class 8 & 9: vrmread_free_ecram + vrm_free_ecram_Reader_Thread (bounded close wait, fixes LQ-C1-06).
class VrmReadFreeEcramView {
public:
    VrmReadFreeEcramView(const std::vector<std::uint8_t> &rails,
                         const std::vector<std::string> &names);

    S02aStatus poll(R8EcTransport &ec, std::vector<VrmTelemetrySample> &out,
                    S02aExecMode mode = S02aExecMode::SafeHardwareWrite,
                    bool asp2206PoutQuirk = false,
                    const W790EcramWrapHint &w790WrapHint = W790EcramWrapHint()) const;
    S02aStatus closeBounded(const std::atomic<bool> &workerFinished, R8Clock &clock,
                            std::uint32_t maxWaitUs = 50000u,
                            std::uint32_t pollStepUs = 1000u) const;
    S02aStatus attemptWrite() const { return rejectReadOnlyVrmWrite("vrmread_free_ecram"); }

private:
    std::vector<std::uint8_t> rails_;
    std::vector<std::string> names_;
};

// Class 10: vrmzenith ("SOC VRM", 3000 ms poll, Core + SOC@0x44, no nested processEvents).
class VrmZenithView {
public:
    static constexpr std::uint32_t kPollIntervalMs = 3000u;
    static constexpr std::uint8_t kSocAddress = 0x44u;

    S02aStatus poll(R8VrmController &coreVrm, R8VrmController &socVrm,
                    std::array<VrmTelemetrySample, 2> &out) const;
    S02aStatus attemptWrite() const { return rejectReadOnlyVrmWrite("vrmzenith"); }
};

// ============================================================================
// 2. Cluster 2 -- ASUS VRM & Voltage Clamp / Latch (4 Classes + vrm1103)
//    asusvrm, v_clamp2, v_clamp3, vlatch
// ============================================================================

// Companion helper vrm1103 (EC-SMBus DRAM AB 0x74 / DRAM CD 0x76).
namespace Vrm1103 {
static constexpr std::uint8_t kAddrDramAb = 0x74u;
static constexpr std::uint8_t kAddrDramCd = 0x76u;

S02aStatus readVoltageMv(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int &outMv);
S02aStatus setVoltageMv(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int mv,
                        S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus disableOcp(R8SmbusI2cTransport &ecsmb, std::uint8_t addr);
} // namespace Vrm1103

// Class 11: asusvrm ("ASUS VRM").
struct AsusVrmInitState {
    int vrmCode = 0;
    bool zenithControlsVisible = false;
    bool isMaximus = false;
    bool isAmd = false;
};

class AsusVrmController {
public:
    S02aStatus init(int checkVrmCode, const std::string &mobo, bool isAmd, bool isAywOc,
                    S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

    const AsusVrmInitState &state() const { return state_; }

    S02aStatus readVcoreMv(R8EcTransport *ec, R8VrmController *vrm, double &outMv) const;
    S02aStatus writeVcoreMv(R8EcTransport *ec, R8VrmController *vrm, double targetMv) const;
    S02aStatus applyLoadline(R8VrmController *vrm, const std::string &text) const;
    S02aStatus disableOcp(R8VrmController *vrm) const;
    S02aStatus applyZenithDramAb(R8SmbusI2cTransport &ecsmb, int mv,
                                 S02aExecMode mode = S02aExecMode::SafeHardwareWrite) const;
    S02aStatus applyZenithDramCd(R8SmbusI2cTransport &ecsmb, int mv,
                                 S02aExecMode mode = S02aExecMode::SafeHardwareWrite) const;
    S02aStatus maxZenithAbcdOcp(R8SmbusI2cTransport &ecsmb) const;

private:
    AsusVrmInitState state_;
    bool initialized_ = false;
};

// Class 12 & 13: v_clamp2 (6.25 mV/LSB) & v_clamp3 (ARL 0.25 mV/LSB).
struct VClampStaticConfig {
    bool isAmd = false;
    bool isArlVClamp3 = false;     // true -> 0.25 mV/LSB Bank 1; false -> 6.25 mV/LSB Bank 3
    bool hasVMin = false; double vminMv = 0.0;
    bool hasVMax = false; double vmaxMv = 0.0;
    bool hasCoMitigator = false; double coMitigatorMv = 0.0;
    bool enableStatic = false;
};

struct VClampDynamicConfig {
    bool isArlVClamp3 = false;
    std::uint8_t bank1Base = 0x12u; // 0x00 on ADL & ARL, 0x12 otherwise
    double ceilLowMv = 0.0;
    double ceilHighMv = 0.0;
    std::uint8_t ceilColdC = 0;
    std::uint8_t ceilHotC = 0;
    double floorLowMv = 0.0;
    double floorHighMv = 0.0;
    std::uint8_t floorColdC = 0;
    std::uint8_t floorHotC = 0;
    bool enableDynamic = false;
    bool writeCoMitigator = false;
    double coMitigatorMv = 0.0;
};

const std::vector<const char *> &vClamp3HiddenWidgets();
bool vClamp3PollingActive(S02aExecMode mode, S02aStatus *status = nullptr);
double interpolateVClampMv(double tempC, std::uint8_t coldC, std::uint8_t hotC,
                           double lowMv, double highMv);
S02aStatus checkVClamp2VisualDelta(const VClampDynamicConfig &cfg);
S02aStatus readIntelPkgTempC(R8LowLevelBus &bus, unsigned cpu, int &outTempC);
S02aStatus readAmdTsi0TempC(R8LowLevelBus &bus, std::uint16_t hwmIndexPort, int &outTempC,
                            S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

S02aStatus readVClampStatic(R8EcTransport &ec, bool isAmd, bool isArlVClamp3,
                            VClampStaticConfig &out);
S02aStatus applyVClampStatic(R8EcTransport &ec, const VClampStaticConfig &cfg,
                             S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
// Explicit edit-box wrapper for v_clamp3::on_pushButton_4_clicked (fixes LQ-C2-03).
S02aStatus applyVClamp3StaticEdits(R8EcTransport &ec,
                                   const std::string &lineEditVMin,
                                   const std::string &lineEdit2VMax,
                                   const std::string &lineEdit3Hidden,
                                   S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus readVClampDynamic(R8EcTransport &ec, bool isArlVClamp3, std::uint8_t bank1Base,
                             VClampDynamicConfig &out);
S02aStatus applyVClampDynamic(R8EcTransport &ec, const VClampDynamicConfig &cfg,
                              S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

// Class 14: vlatch ("VLatch", EC[1, 0x64..0x68], 6.25 mV/LSB, 100 ms timer).
S02aStatus readVLatch(R8EcTransport &ec, S02aExecMode mode,
                      double &vminMv, double &vmaxMv, std::uint32_t &pkToPkMv);
std::array<std::string, 3> formatVLatchDisplay(
    double vminMv, double vmaxMv, std::uint32_t pkToPkMv,
    S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus setVLatchRunning(R8EcTransport &ec, bool start);
S02aStatus closeVLatch(R8EcTransport &ec, S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

// ============================================================================
// 3. Cluster 3 -- DOS & Dynamic EDC (4 Classes)
//    dos, heavy_dos, ringdos, dyn_edc
// ============================================================================

struct DosConfig {
    bool hasCurrent = true; std::uint8_t currentA = 0;
    bool hasTemp = true;    std::uint8_t tempC = 0;
    bool hasHyst = true;    std::uint8_t hyst = 0;
};

struct HeavyDosConfig {
    std::uint16_t currentA = 0;
    std::uint8_t tempC = 0;
    std::uint8_t hyst = 0;
    bool dynCo = false;
    bool hasPeak = false;
    std::uint32_t peakA = 0;
};

struct RingDosConfig {
    bool hasCurrent = false; // false == "default" (skips EC[1,0x98] write!)
    std::uint8_t currentA = 0;
    std::uint8_t lowRatio = 42;
    std::uint8_t highRatio = 47;
    std::uint8_t sleepThreads = 0;
    std::uint16_t lowMv = 0;
    std::uint16_t highMv = 0;
};

struct RingDosEdits {
    std::string currentText;      // "default" skips write
    std::string lowRatioText;     // "default" -> 42
    std::string highRatioText;    // "default" -> 47
    std::string sleepThreadsText; // "0" or "default" -> computed topology count
    std::string lowMvText;        // "default" -> 0
    std::string highMvText;       // "default" -> 0
};

struct DynEdcSlotConfig {
    static constexpr std::uint16_t kUnusedThreshold = 65000u; // 0xfde8 sentinel
    static constexpr std::uint8_t kActionCcdPriority = 0x0au;
    static constexpr std::int32_t kAction0aOffset = 0xe0;     // 224

    std::uint8_t algoIdx = 0; // 0..2
    bool enable = false;
    std::uint8_t cond = 0;    // 0..2
    std::uint8_t action = 0;  // 0..10 (comboIndex + 1)
    std::uint8_t currentLevel = 0xffu; // read-only live EC[1,0xc5]
    std::uint16_t t1 = kUnusedThreshold;
    std::uint16_t t2 = kUnusedThreshold;
    std::int32_t v1 = 0;
    std::int32_t v2 = 0;
    std::int32_t v3 = 0;
};

S02aStatus readDos(R8EcTransport &ec, DosConfig &out);
S02aStatus applyDos(R8EcTransport &ec, const DosConfig &cfg);

S02aStatus readHeavyDos(R8EcTransport &ec, R8VrmController *vrm, HeavyDosConfig &out);
S02aStatus applyHeavyDos(R8EcTransport &ec, R8VrmController *vrm, const HeavyDosConfig &cfg);

std::uint8_t computeRingDosDefaultSleepThreads(unsigned eCores, unsigned pThreads, bool htEnabled);
S02aStatus parseRingDosEdits(const RingDosEdits &edits, unsigned eCores, unsigned pThreads,
                             bool htEnabled, RingDosConfig &out);
S02aStatus readRingDos(R8EcTransport &ec, unsigned eCores, unsigned pThreads, bool htEnabled,
                       RingDosConfig &out, std::array<std::string, 6> *displayOut = nullptr);
S02aStatus applyRingDos(R8EcTransport &ec, const RingDosConfig &cfg);

S02aStatus readDynEdcSlot(R8EcTransport &ec, std::uint8_t algoIdx, DynEdcSlotConfig &out,
                          std::string *levelLabelOut = nullptr);
S02aStatus applyDynEdcSlot(R8EcTransport &ec, const DynEdcSlotConfig &cfg);
S02aStatus closeDynEdc(bool &timerRunning, S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

// ============================================================================
// 4. Cluster 4 -- Fan Control Subsystem (2 Classes + SIO + ASUS_FAN_CTL)
//    fan_control, fan_control_Working_Thread
// ============================================================================

struct FanChannelInfo {
    std::uint8_t index;
    std::uint8_t bank;
    const char *internalName;
    const char *displayHeader;
    std::uint8_t rpmHiReg; // Bank 4 BE u16 high byte (low byte = rpmHiReg + 1)
};

const std::array<FanChannelInfo, 7> &fanChannelTable();

struct FanChannelSettings {
    std::uint8_t mode = 0;
    std::uint8_t manualDuty = 0;
    std::uint8_t tempSrc[3] = {0, 0, 0};
    bool tempCompEnable = false;
    std::uint8_t pwm[4] = {0, 0, 0, 0};
    std::uint8_t temp[4] = {0, 0, 0, 0}; // clamped <= 125 C (0x7d)
    std::uint8_t tempTol = 0;
    std::uint8_t critTol = 0;
    std::uint8_t critTemp = 0;
    std::uint8_t stepUpTime = 0;
    std::uint8_t stepUpVal = 0;
    std::uint8_t stepDownTime = 0;
    std::uint8_t stepDownVal = 0;
    std::uint8_t critDuty = 0;
    bool critDutyEnable = false;
    bool smartFan4Enable = false;
};

struct FanCurvePoint {
    std::uint8_t tempC = 0;
    int dutyPercent = 0;
};

struct FanLiveTelemetry {
    double dutyPercent = 0.0;
    std::uint16_t rpm = 0;
    int sourceTempC = 0;
};

// Nuvoton SIO low-level banked access (fixes LQ-C4-01 missing exit_ef(0xaa)).
S02aStatus initNuvotonSio(R8LowLevelBus &bus, std::uint16_t &hwmIndexPort,
                          S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus sioReadData(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                       std::uint8_t bank, std::uint8_t reg, std::uint8_t &out,
                       S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus sioWriteData(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                        std::uint8_t bank, std::uint8_t reg, std::uint8_t value,
                        S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus probeNuvotonSioVendor(R8LowLevelBus &bus, std::uint16_t &hwmIndexPort,
                                 bool &supported,
                                 S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

// ASUS_FAN_CTL primitives (fixes LQ-C4-02 set_fan_mode wrong reg & LQ-C4-03 sticky comparator).
S02aStatus setFanMode(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                      std::uint8_t channelIdx, std::uint8_t fanMode,
                      S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus setTemperatureComparator(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                                    std::uint8_t channelIdx, bool enable,
                                    S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus setSmartFan4Enable(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                              std::uint8_t channelIdx, bool enable,
                              S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus readFanChannel(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                          std::uint8_t channelIdx, FanChannelSettings &out,
                          S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus applyFanChannel(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                           std::uint8_t channelIdx, const FanChannelSettings &cfg,
                           S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus readFanTelemetry(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                            std::uint8_t channelIdx, FanLiveTelemetry &out,
                            S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

int fanSliderPercent(int raw, int maxVal);
std::uint8_t fanStepTimeInvert(std::uint8_t rawOrSlider);
int fanStepSpeedPercent(std::uint8_t rawDelayReg);
std::vector<FanCurvePoint> buildFanCurvePoints(const FanChannelSettings &cfg);

// Exact 7x24 .fan CSV codec.
S02aStatus parseFanProfileCsv(const std::string &csv, FanChannelSettings (&out)[7]);
std::string serializeFanProfileCsv(const FanChannelSettings (&in)[7]);
S02aStatus applyFanProfileCsv(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                              const std::string &csv, FanChannelSettings (&applied)[7],
                              S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

// Per-instance cooperative worker session (replaces unsynchronized globals & missing wait(), LQ-C4-04).
class FanControlSession {
public:
    static constexpr std::uint32_t kGuiTimerMs = 1000u;
    static constexpr std::uint32_t kWorkerSleepUs = 10000u;

    FanControlSession() : activeChannel_(0), paused_(false), closed_(false) {}

    void setActiveChannel(std::uint8_t ch) { if (ch < 7u) activeChannel_ = ch; }
    std::uint8_t activeChannel() const { return activeChannel_; }
    void setPaused(bool p) { paused_.store(p); }
    bool paused() const { return paused_.load(); }
    void requestClose() { closed_.store(true); }
    bool closed() const { return closed_.load(); }

    S02aStatus pollStep(R8LowLevelBus &bus, std::uint16_t hwmIndexPort,
                        S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
    const FanLiveTelemetry &telemetry() const { return telemetry_; }

private:
    std::uint8_t activeChannel_;
    std::atomic<bool> paused_;
    std::atomic<bool> closed_;
    FanLiveTelemetry telemetry_;
};

// ============================================================================
// 5. Cluster 5 -- Intel Extended Motherboard Panels (6 Classes + vrm2940)
//    adl_mb, arl_mb, nvl_mb, nvl_mb2, nvl_tuners, nvl_vrm_module
// ============================================================================

// Companion helper vrm2940 (EC-SMBus paged word registers, default addr 0x44).
namespace Vrm2940 {
static constexpr std::uint8_t kDefaultAddr = 0x44u;

S02aStatus readVcoreMv(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int &outMv);
S02aStatus writeVcoreMv(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int mv,
                        S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus readLoadline(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int &outLevel);
S02aStatus setLoadline(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int level);
S02aStatus readOcp1(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int &outVal);
S02aStatus writeOcp1(R8SmbusI2cTransport &ecsmb, std::uint8_t addr, int val);
} // namespace Vrm2940

// Class 21: adl_mb
enum class AdlBoardKind { Maximus, Strix, Prime, Pro, Unknown };
AdlBoardKind classifyAdlBoard(const std::string &mobo);
bool adlMbTxVddqVisible(AdlBoardKind kind);

struct AdlMbSnapshot {
    int vcoreMv = 0;
    int vccinMv = 0;
    double mcVddqMv = 0.0;
    int vccsfrMv = 1050;
    int vccstgMv = 1050;
    int pch082Mv = 820;
    int pch105Mv = 1050;
    int v1p8Mv = 1800;
    double txVddqMv = 0.0;
    int vdd2Mv = 1100;
    int vcoreLl = 1;
    int vccinLl = 1;
    int vcoreOcp = 0;
    int vccinOcp = 0;
};

struct AdlMbVoltageEdits {
    bool hasVcore = false;   int vcoreMv = 0;
    bool hasVccin = false;   int vccinMv = 0;
    bool hasMcVddq = false;  double mcVddqMv = 0.0;
    bool hasVccsfr = false;  int vccsfrMv = 0;
    bool hasVccstg = false;  int vccstgMv = 0;
    bool hasPch082 = false;  int pch082Mv = 0;
    bool hasPch105 = false;  int pch105Mv = 0;
    bool hasV1p8 = false;    int v1p8Mv = 0;
    bool hasTxVddq = false;  double txVddqMv = 0.0;
    bool hasVdd2 = false;    int vdd2Mv = 0;
};

struct AdlMbTuningEdits {
    bool hasVcoreLl = false;  int vcoreLl = 1;
    bool hasVccinLl = false;  int vccinLl = 1;
    bool hasVcoreOcp = false; int vcoreOcp = 0;
    bool hasVccinOcp = false; int vccinOcp = 0;
};

S02aStatus readAdlMb(AdlBoardKind kind, R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                     R8VrmController &vrm, AdlMbSnapshot &out);
S02aStatus applyAdlMbVoltages(AdlBoardKind kind, R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                              R8VrmController &vrm, const AdlMbVoltageEdits &edits,
                              S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus applyAdlMbTuning(R8SmbusI2cTransport &ecsmb, R8VrmController &vrm,
                            const AdlMbTuningEdits &edits);

// Class 22: arl_mb (fixes LQ-C5-06 1.8V_SOC write clobbering (0x20,1) MC Volt!).
struct ArlMbSnapshot {
    int vcoreMv = 0;
    int vccsaMv = 0;
    int vccioMv = 1250;
    int rail1v8CpuMv = 1800;
    int rail1v8SocMv = 1800;
    int rail1v8DdrMv = 1800;
    int rail1v8QuietMv = 1800;
    int vnnaonMv = 0;
    int mcVoltMv = 1100;
    int rail1v8AMv = 1800;
    int rail0v82Mv = 820;
    int vcoreLl = 1;
    int vccsaLl = 1;
    int vcoreOcp = 0;
    int vccsaOcp = 0;
};

struct ArlMbVoltageEdits {
    bool hasVcore = false;        int vcoreMv = 0;
    bool hasVccsa = false;        int vccsaMv = 0;
    bool hasVccio = false;        int vccioMv = 0;
    bool has1v8Cpu = false;       int rail1v8CpuMv = 0;
    bool has1v8Soc = false;       int rail1v8SocMv = 0;
    bool has1v8Ddr = false;       int rail1v8DdrMv = 0;
    bool has1v8Quiet = false;     int rail1v8QuietMv = 0;
    bool hasVnnaon = false;       int vnnaonMv = 0;
    bool hasMcVolt = false;       int mcVoltMv = 0;
    bool has1v8A = false;         int rail1v8AMv = 0;
    bool has0v82 = false;         int rail0v82Mv = 0;
};

struct ArlMbTuningEdits {
    bool hasVcoreLl = false;  int vcoreLl = 1;
    bool hasVccsaLl = false;  int vccsaLl = 1;
    bool hasVcoreOcp = false; int vcoreOcp = 0;
    bool hasVccsaOcp = false; int vccsaOcp = 0;
};

S02aStatus readArlMb(R8SmbusI2cTransport &ecsmb, R8VrmController &vrm78a,
                     R8VrmController &vrm78b, R8VrmController &vrmB7d,
                     ArlMbSnapshot &out);
S02aStatus applyArlMbVoltages(R8SmbusI2cTransport &ecsmb, R8VrmController &vrm78a,
                              R8VrmController &vrm78b, R8VrmController &vrmB7d,
                              const ArlMbVoltageEdits &edits,
                              S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus applyArlMbTuning(R8VrmController &vrm78a, R8VrmController &vrm78b,
                            const ArlMbTuningEdits &edits);

// Class 23: nvl_mb (ONLY S02a class changed in New ELF: 0x8469 hide-6 + wr_svid_cmd(0,0x33,0) + .vro fixes).
struct NvlMbProbeResult {
    bool isVrm0xb56 = false;
    bool hideQuietRails = false; // true when checkvrm()==0x16 && ECSMB(0x40,0x39)==0x8469
    bool spawnVrmModule = false; // true when isMaximusOrHighVrm && !isVrm0xb56
    std::uint16_t secondaryVrmCode = 0;
    std::uint16_t probeWord0x39 = 0;
};

const std::vector<const char *> &nvlMbHiddenQuietWidgets();

S02aStatus probeNvlMbCapabilities(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                                  int checkVrmCode, bool isMaximus,
                                  NvlMbProbeResult &out,
                                  S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus probeNvlMbCapabilitiesFull(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                                      int checkVrmCode, bool isMaximus,
                                      bool hasEcsmbC0, bool hasEcsmb48, bool hasEcsmb4c,
                                      NvlMbProbeResult &out,
                                      S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

S02aStatus applyNvlMbVcore(R8VrmController &vrm, int targetMv, bool isVrm0xb56,
                           bool isVrm1356, S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus readNvlMbCascaded1v8Soc(R8SmbusI2cTransport &ecsmb, int &outMv);
S02aStatus applyNvlMbCascaded1v8Soc(R8SmbusI2cTransport &ecsmb, int targetMv,
                                    bool fromVroLoad,
                                    S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

struct NvlMbVoltageEdits {
    bool hasVcore = false;      int vcoreMv = 0;
    bool hasGt = false;         int gtMv = 0;
    bool hasVccsa = false;      int vccsaMv = 0;
    bool hasVccioQuiet = false; int vccioQuietMv = 0;
    bool hasVccio = false;      int vccioMv = 0;
    bool has1v8Cpu = false;     int rail1v8CpuMv = 0;
    bool has1v8Soc = false;     int rail1v8SocMv = 0;
    bool has1v8Quiet = false;   int rail1v8QuietMv = 0;
    bool hasVnnaon = false;     int vnnaonMv = 0;
    bool hasVnnQuiet = false;   int vnnQuietMv = 0;
    bool hasMcVolt = false;     int mcVoltMv = 0;
    bool has1v8A = false;       int rail1v8AMv = 0;
    bool has0v85 = false;       int rail0v85Mv = 0;
    bool has1v25 = false;       int rail1v25Mv = 0;
};

struct NvlMbTuningEdits {
    bool hasVcoreOffset = false; int vcoreOffsetMv = 0;
    bool hasVcoreLl = false;     int vcoreLl = 1;
    bool hasVccsaLl = false;     int vccsaLl = 1;
    bool hasVcoreOcp = false;    int vcoreOcp = 0;
    bool hasVccsaOcp = false;    int vccsaOcp = 0;
};

struct NvlMbVLimitEdits {
    bool hasVMax = false; int vmaxMv = 0;
    bool hasVMin = false; int vminMv = 0;
};

// 14-row .vro profile for nvl_mb.
struct NvlMbVroProfile {
    double vccsaMv = 0.0;
    double vcoreMv = 0.0;
    double vcoreLl = 1.0;
    double vccsaLl = 1.0;
    double vcoreOcp = 0.0;
    double vccsaOcp = 0.0;
    double vnnaonMv = 770.0;
    double vnnQuietMv = 770.0;
    double vcoreLlRow4 = 1.0;
    double vccioMv = 1250.0;
    double rail1v8CpuMv = 1800.0;
    double rail1v8SocMv = 1800.0;
    double rail1v8DdrMv = 1800.0;
    double rail1v8QuietMv = 1800.0;
    double mcVoltMv = 1100.0;
    double rail1v8AMv = 1800.0;
    double rail0v85Mv = 850.0;
    double vccioQuietMv = 1250.0;
};

S02aStatus applyNvlMbVoltages(R8SmbusI2cTransport &ecsmb,
                              R8VrmController &primaryVrm,
                              R8VrmController &secondaryVrm,
                              bool isVrm0xb56, bool secondaryHasMultiRail,
                              const NvlMbVoltageEdits &edits,
                              S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus applyNvlMbTuning(R8VrmController &primaryVrm, const NvlMbTuningEdits &edits);
S02aStatus applyNvlMbVLimits(R8VrmController &primaryVrm, const NvlMbVLimitEdits &edits);
std::string serializeNvlMbVroCsv(const NvlMbVroProfile &p);
S02aStatus parseNvlMbVroCsv(const std::string &csv, NvlMbVroProfile &out);
S02aStatus applyNvlMbVroProfile(R8SmbusI2cTransport &ecsmb,
                                R8VrmController &primaryVrm,
                                R8VrmController &secondaryVrm,
                                bool isVrm0xb56, bool secondaryHasMultiRail,
                                const NvlMbVroProfile &p,
                                S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

// Class 24: nvl_mb2 (VZEDC, VRM_PARENT(0xe74) + MB_SMB, fixes LQ-C5-04 & LQ-C5-05, 11-row .vro).
struct NvlMb2VoltageEdits {
    bool hasVcore = false;    int vcoreMv = 0;
    bool hasGt = false;       int gtMv = 0;
    bool hasVccsa = false;    int vccsaMv = 0;
    bool has1v8Cpu = false;   int rail1v8CpuMv = 0;
    bool has1v8Soc = false;   int rail1v8SocMv = 0;
    bool has1v8Quiet = false; int rail1v8QuietMv = 0;
    bool hasMcVolt = false;   int mcVoltMv = 0;
    bool has1v8A = false;     int rail1v8AMv = 0;
};

struct NvlMb2VroProfile {
    double vccsaMv = 0.0;
    double vcoreMv = 0.0;
    double vcoreLl = 1.0;
    double vccsaLl = 1.0;
    double vcoreOcp = 0.0;
    double vccsaOcp = 0.0;
    double row2Stub = 770.0;
    double vcoreLlRow3 = 1.0;
    double row4Stub = 1250.0;
    double rail1v8CpuMv = 1800.0;
    double rail1v8SocMv = 1800.0;
    double row7Stub = 1800.0;
    double rail1v8QuietMv = 1800.0;
    double mcVoltMv = 1100.0;
    double rail1v8AMv = 1800.0;
};

S02aStatus applyNvlMb2Voltages(R8SmbusI2cTransport &mbSmb, R8VrmController &vrmE74,
                               const NvlMb2VoltageEdits &edits,
                               S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus applyNvlMb2Tuning(R8VrmController &vrmE74, const NvlMbTuningEdits &edits);
std::string serializeNvlMb2VroCsv(const NvlMb2VroProfile &p);
S02aStatus parseNvlMb2VroCsv(const std::string &csv, NvlMb2VroProfile &out);
S02aStatus applyNvlMb2VroProfile(R8SmbusI2cTransport &mbSmb, R8VrmController &vrmE74,
                                 const NvlMb2VroProfile &p,
                                 S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

// Class 25: nvl_tuners (EC[2,0x58]=0x0f -> EC[2,0x5c] -> 0x00 + inverted-sign VBoost).
struct NvlTunersState {
    bool cuDie1Enable = false; // bit 0
    bool cuDie0Enable = false; // bit 1
    bool hubDieEnable = false; // bit 2
    bool ln2Ctl2Enable = false;// bit 3
    int cuDie0VBoost = 0;      // (0x26, 1) inverted 7-bit sign-mag
    int hubDieVBoost = 0;      // (0x26, 2) inverted 7-bit sign-mag
    int cuDie1VBoost = 0;      // (0x20, 2) inverted 7-bit sign-mag
};

S02aStatus readNvlTuners(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb, NvlTunersState &out);
S02aStatus applyNvlTuners(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                          const NvlTunersState &cfg,
                          S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

// Class 26: nvl_vrm_module ("NVL VRM Tuners", vrm1356 PMBus 0x2b/0x24 + MFR 0xcd subcmds).
struct NvlVrmModuleState {
    int vminMv = 0;
    int vmaxMv = 0;
    double gamerLlMOhm = 0.0; // raw * 5.0 / 256.0
    std::uint8_t ioutScaleIdx = 0; // 0..3 (100/75/50/25%)
    std::uint8_t tempScaleIdx = 0; // 0..1 (100/50%)
    std::uint8_t slewUpIdx = 0;    // 0..15 (2.5..40 mV/uS)
    std::uint8_t slewDownIdx = 0;  // 0..15 (Same as Up / 0.25..3.75x)
};

S02aStatus readNvlVrmModule(R8VrmController &vrm1356, NvlVrmModuleState &out);
S02aStatus applyNvlVrmModule(R8VrmController &vrm1356, const NvlVrmModuleState &cfg);

// ============================================================================
// 6. Cluster 6 -- AMD AM5 Extended Motherboard Panels (2 Classes + clkgen_9595)
//    am5_mb3, am5_mb4
// ============================================================================

// Class 27: am5_mb3 (EC Bank 4 mux, 3.90625 mV MC Volt, TMC 6.25 mV, 1.8VPLL, 0xd2 BCLK).
struct Am5Mb3VoltageEdits {
    bool hasVcore0 = false;     int vcore0Mv = 0;
    bool hasVsoc = false;       int vsocMv = 0;
    bool hasVmisc = false;      int vmiscMv = 0;
    bool hasMcVolt = false;     double mcVoltMv = 0.0;
    bool hasCore0Off = false;   int core0OffsetMv = 0;
    bool hasSocOff = false;     int socOffsetMv = 0;
    bool hasMiscOff = false;    int miscOffsetMv = 0;
    bool has1v8Pll = false;     int rail1v8PllMv = 0;
    bool hasTmc = false;        double tmcMv = 0.0;
    bool hasEnable = false;     bool enableBit = false;
};

struct Am5Mb3Snapshot {
    int vcore0Mv = 0;
    int vsocMv = 0;
    int vmiscMv = 0;
    double mcVoltMv = 0.0;
    int rail1v8PllMv = 1800;
    double tmcMv = 0.0;
    bool enabled = false;
    int vcoreLl = 1;
    bool clk0Visible = true;
};

S02aStatus probeAm5Mb3ClockGen(R8SmbusI2cTransport &ecsmb, bool &clk0Visible);
S02aStatus readAm5Mb3(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb, R8VrmController &vrm,
                      bool alternateBoard, bool clk0Visible, Am5Mb3Snapshot &out);
S02aStatus applyAm5Mb3Voltages(R8EcTransport &ec, R8SmbusI2cTransport &ecsmb,
                               bool alternateBoard, const Am5Mb3VoltageEdits &edits,
                               S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus applyAm5Mb3Loadline(R8VrmController &vrm, int level);
S02aStatus syncAm5Mb3Scratch(std::uint32_t &scratch0, std::uint32_t &scratch1,
                             bool strapIsOne, double fd1Mhz, double fd0Mhz);

// Class 28: am5_mb4 (vrm2308 + 0xe58 + FCH SMB + clkgen_9595).
struct Am5Mb4VoltageEdits {
    bool hasVcore = false;    int vcoreMv = 0;
    bool hasVsoc = false;     int vsocMv = 0;
    bool hasVmisc = false;    int vmiscMv = 0;
    bool hasMcVolt = false;   int mcVoltMv = 0;
    bool has1v8Pll = false;   int rail1v8PllMv = 0;
    bool hasCoreOff = false;  int coreOffsetMv = 0;
    bool hasSocOff = false;   int socOffsetMv = 0;
    bool hasMiscOff = false;  int miscOffsetMv = 0;
};

S02aStatus applyAm5Mb4Voltages(R8VrmController &vrm2308, R8VrmController &vrmE58,
                               R8SmbusI2cTransport &fchSmb,
                               const Am5Mb4VoltageEdits &edits,
                               S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus applyAm5Mb4Loadline(R8VrmController &vrm2308, int level);

// Companion helper clkgen_9595 (slave 0xd2, BE16 reg framing on 0xd0/0xd2, zero detached threads!).
namespace Clkgen9595 {
static constexpr std::uint8_t kSlaveAddr = 0xd2u;
static constexpr std::uint8_t kCmdRegHiLo = 0xd0u;
static constexpr std::uint8_t kCmdData    = 0xd2u;

S02aStatus readByte(R8SmbusI2cTransport &smb, std::uint16_t reg, std::uint8_t &out);
S02aStatus writeByte(R8SmbusI2cTransport &smb, std::uint16_t reg, std::uint8_t val);
S02aStatus prologue(R8SmbusI2cTransport &smb);
S02aStatus getFreqMhz(R8SmbusI2cTransport &smb, bool isCpuDomain, float &outMhz);
S02aStatus updateFodiv(R8SmbusI2cTransport &smb, float targetMhz,
                       S02aExecMode mode = S02aExecMode::SafeHardwareWrite);
S02aStatus getButtonStepPpm(R8SmbusI2cTransport &smb, double &outPpm);
S02aStatus setButtonStepPpm(R8SmbusI2cTransport &smb, std::uint8_t expBits,
                            std::uint16_t stepCount);
} // namespace Clkgen9595

S02aStatus applyClkgen9595Freq(R8SmbusI2cTransport &smb, R8Clock &clock,
                               bool isCpuDomain, float prevMhz, float targetMhz,
                               S02aExecMode mode = S02aExecMode::SafeHardwareWrite);

} } } // namespace octool::core::s02a
