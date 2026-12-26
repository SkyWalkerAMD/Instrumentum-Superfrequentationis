// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel.h"
#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace octool { namespace core {

// ============================================================================
// R8.4-S08 (5 DB Query Classes) & R8.4-S09 (4 Bluetooth Remote Control Classes)
// Pure C++11 Core & Mockable Backends (Zero Qt / Zero OS Headers)
//
// S08 Classes (Tier 2, 195,707 B in octool-linux/octool):
//   1. diesense     (0x7e38a0) -- Die Sense Voltage & Current Predictor
//   2. eff_cal      (0x806270) -- Intel Benchmark Efficiency Evaluator (10 tests)
//   3. intelvf      (0x8f90e0) -- Intel V/F Sampler & Curve Estimator (ADL/pre-ADL)
//   4. hedt_query   (0x830470) -- Intel HEDT (X299) CSV Query, Apply & BIOS Audit
//   5. intel_client (0x83f9f0) -- Intel Client 12-Matrix VMin Predictor & Plotter
//
// S09 Classes (Tier 1, 38,966 B in octool-linux/octool):
//   6. Chat            (0x4fd480) -- BT Remote Monitor Session & Telemetry Server
//   7. ChatClient      (0x4fe4e0) -- RFCOMM Client Session
//   8. ChatServer      (0x4ff140) -- RFCOMM Server & SDP Advertiser
//   9. RemoteSelector2 (0x501540) -- RFCOMM UUID Service Discovery & Auto-Select
// ============================================================================

enum class R84S08S09Policy {
    SafeHardwareWrite, // Default: applies all S08-B1..B6 & S09-B1..B9 bug fixes
    FaithfulElfReplay  // Opt-in differential/witness mode reproducing ELF quirks safely
};

struct R84S08S09Status {
    int error = 0;            // 0 or negative -errno
    bool showsDialog = false;
    std::string dialogTitle;
    std::string dialogText;
    std::string detail;
};

struct R84S08S09ClassInfo {
    const char *sliceId;      // "R8.4-S08" or "R8.4-S09"
    const char *className;
    const char *qtBaseClass;
    std::uint32_t elfSizeOf;
    const char *ctorVa;
    const char *actionName;   // nullptr for helper/sub-class
};

// Authoritative 9-class inventory (5 S08 + 4 S09).
const std::vector<R84S08S09ClassInfo> &r84S08S09ClassInventory();

// ============================================================================
// PART A -- R8.4-S08: Shared Math, Scalers, EC Loadline & Mockable Seams
// ============================================================================

// Pure C++11 CSV file & vid.csv writer seam for hedt_query (zero filesystem I/O
// required in unit tests).
class R8CsvFileSource {
public:
    virtual ~R8CsvFileSource() = default;
    virtual int loadMatrix(const std::string &path,
                           std::vector<std::vector<double>> &out) const = 0;
    virtual int writeText(const std::string &path,
                          const std::string &content) {
        (void)path;
        (void)content;
        return 0;
    }
};

// Deterministic telemetry sampling seam replacing raw busy-spin threads
// (keep1/keep1b/main_loop/big_loop) in intelvf & intel_client.
class R8SampleSource {
public:
    virtual ~R8SampleSource() = default;
    virtual int sampleVidMv(unsigned sampleIndex, int &vidMvOut) = 0;
    virtual int sampleCurrentA(unsigned sampleIndex, int &currentAOut) = 0;
};

// Shared math helpers matching ELF symbols (0x4f8460, 0x4d37b0, 0x4f0630,
// 0x4f0690, 0x4f0070, 0x4f0130).
int r84CalculateVolt(const std::vector<double> &x,
                     const std::vector<double> &coef,
                     double &out);
std::vector<double> r84GetPolyX(const std::vector<double> &x, int deg);
int r84ScaleLinear(int val, double p0, double p1);
int r84GetOutput(const std::vector<std::vector<double>> &mat,
                 const std::vector<std::vector<double>> &query);
int r84SortRows(std::vector<std::vector<double>> &mat, std::size_t col);
double r84SumRows(const std::vector<double> &values);

// CPU SKU scalers (get_scaler 0x4f0170 & get_scaler_390 0x4f0990).
struct R84CpuScalerInfo {
    int error = 0;
    int gen = 0;
    int cores = 0;
    int baseMhz = 0;
    int turboMhz = 0;
    int threadsPerCore = 0;
    bool matchedKnownSku = false;
    bool adlRecursionGuarded = false;                // S08-B1 safe guard active
    bool legacyAdlInfiniteRecursionWitnessed = false; // S08-B1 witness in replay mode
};

R84CpuScalerInfo r84GetScalerHedt(const std::string &brand, int logicalCpus);
R84CpuScalerInfo r84GetScaler390(const std::string &brand,
                                 bool isAdl,
                                 int logicalCpus,
                                 R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);

// EC / VRM Loadline lookup (rd_ec_ll_comet 0x3be9a0, jump table 0x1646464).
struct R84EcLoadlineReading {
    int error = 0;
    int level = 4;
    double mohm = 0.99;
    std::uint8_t rawEcF1 = 0;
};

R84EcLoadlineReading r84ReadEcLoadlineComet(int vrmType,
                                            R8EcTransport *ec,
                                            int vrmDirectLevel = 0);

// ============================================================================
// S08 Class 1: diesense (Die Sense Predict, 0x7e38a0, Zero HW I/O)
// ============================================================================

struct R84DieSenseInputs {
    unsigned freqMhz = 5000u;
    unsigned vidMv = 1250u;
    double acdcLoadlineMohm = 0.99;
    double vrmLoadlineMohm = 0.99;
    unsigned cores = 10u;
    unsigned threadsPerCore = 2u;
    double coolerScore = 163.0;
};

struct R84DieSenseStringInputs {
    std::string freqMhz;          // empty -> 5000
    std::string vidMv;            // empty -> 1250
    std::string acdcLoadlineMohm; // empty -> 0.99
    std::string vrmLoadlineMohm;  // empty -> 0.99
    std::string cores;            // empty -> 10
    std::string threadsPerCore;   // empty -> 2
    std::string coolerScore;      // empty -> 163.0
};

struct R84DieSenseResult {
    R84S08S09Status status;
    R84DieSenseInputs resolvedInputs;
    int r1Linear = 0;
    double r2Poly = 0.0;
    int r3LowFreq = 0;
    int branchTaken = 0; // 1: <=4499, 2: 4500..5200 && cores<=10 && cooler<=450, 3: else
    int predictedCurrentA = 5;
    int predictedDieSenseMv = 0;
    bool currentFloorApplied = false;
    bool legacyEmptyC2HalvingWitnessed = false; // S08-B2 witness
    std::string formattedOutput;
};

const std::vector<double> &r84DieSenseC1();
const std::vector<double> &r84DieSenseC2();
const std::vector<double> &r84DieSenseC3();

class R84DieSensePredictor {
public:
    explicit R84DieSensePredictor(
        R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);

    const char *windowTitle() const { return "Die Sense Predict"; }
    R84S08S09Policy policy() const { return policy_; }

    R84DieSenseResult predict(const R84DieSenseInputs &inputs) const;
    R84DieSenseResult predictFromStrings(const R84DieSenseStringInputs &strings) const;

private:
    R84S08S09Policy policy_;
};

// ============================================================================
// S08 Class 2: eff_cal (Eff Eval, 0x806270, Zero HW I/O)
// ============================================================================

enum class R84EffBenchmark {
    CinebenchR11_5 = 0,  // score
    CinebenchR15 = 1,    // score
    Geekbench3Multi = 2, // score
    GpuPi1B = 3,         // time
    PiFast = 4,          // time
    SuperPi1M = 5,       // time
    SuperPi32M = 6,      // time
    WPrime32M = 7,       // time
    WPrime1024M = 8,     // time
    X265_4K = 9          // score
};

enum class R84EffVendor {
    Intel = 0,
    Amd = 1
};

struct R84EffInputs {
    R84EffBenchmark benchmark = R84EffBenchmark::CinebenchR15;
    R84EffVendor vendor = R84EffVendor::Intel;
    unsigned cores = 8u;
    unsigned freqMhz = 5000u;
    double score = 0.0;        // used for indices 0, 1, 2, 9
    double minutes = 0.0;      // used for indices 3..8
    double seconds = 0.0;      // used for indices 3..8
    bool hasScoreField = false;
    bool hasCoresField = true;
    bool hasFreqField = true;
    bool hasMinutesField = false;
    bool hasSecondsField = false;
};

struct R84EffResult {
    R84S08S09Status status;
    bool computed = false;
    bool amdUnimplementedNoOp = false;
    bool zeroFreqGuarded = false;              // S08-B3 fix
    bool legacyZeroFreqUnguardedWitnessed = false; // S08-B3 replay witness
    double totalSeconds = 0.0;
    double efficiency = 0.0;
    std::string formattedOutput;               // "Efficiency is <g6>"
};

const std::vector<const char *> &r84EffBenchmarkNames();
bool r84EffIsTimeBased(R84EffBenchmark bench);
const std::vector<double> &r84EffWPrime1024mLongCoefs();

class R84EffEvaluator {
public:
    explicit R84EffEvaluator(
        R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);

    const char *windowTitle() const { return "Eff Eval"; }
    static const char *initialHintText() {
        return "1.0 means good efficiency, the higher the better.\n"
               "Records usually lie in the 1.021 range.";
    }
    R84S08S09Policy policy() const { return policy_; }

    R84EffResult evaluate(const R84EffInputs &inputs) const;

private:
    R84S08S09Policy policy_;
};

// ============================================================================
// S08 Class 3: intelvf (Intel VF, 0x8f90e0)
// ============================================================================

struct R84IntelVfPoint {
    int freqMhz = 0;
    int vidMv = 0;
    int dieSenseMv = 0;
};

struct R84IntelVfConfig {
    bool isAdl = true;
    std::string brandString = "Intel Core i9-12900K";
    int logicalThreads = 24;
    int physicalCores = 16;
    int pCoreCount = 8;
    int eCoreCount = 8;
    int vrmType = 5;
    int vrmDirectLevel = 4;
    std::array<int, 8> fused1Ad = {{52, 52, 50, 50, 49, 49, 49, 49}};
    std::array<int, 8> live1Ad = {{52, 52, 50, 50, 49, 49, 49, 49}};
    std::array<int, 8> live650 = {{39, 39, 39, 39, 39, 39, 39, 39}};
    double acLlMohm = 0.45;
    double dcLlMohm = 0.99;
    double coolerScore = 163.0; // this+0x1d0 -> features14[5] (ELF default 163)
    std::uint8_t ecRamBank4Off5 = 1u;
    int intelPrefix = 12;
    int intelSuffix = 1;
    // Deterministic witness seed for S08-B5 [rsp+0xbc] in FaithfulElfReplay
    // (never reads uninitialized stack memory; completely UB-free).
    int legacyUninitStackSeed = 137;
    // Bounded MSR 0x150 RUN_BUSY (bit 63) poll limits in SafeHardwareWrite.
    unsigned maxOcMailboxPolls = 1000u;
    std::uint32_t ocMailboxPollDelayUs = 10u;
};

struct R84IntelVfSampleTrace {
    int error = 0;
    bool usedAdlPath = false;
    int avgVidMv = 0;
    int avgCurrentA = 0;
    int trueVidMv = 0;
    int baseFreqMhz = 0;
    int vrmLevel = 0;
    double vrmLlMohm = 0.0;
    std::uint32_t savedDomain0 = 0;
    std::uint32_t savedDomain5 = 0;
    std::uint32_t savedDomain2 = 0;
    std::uint32_t savedMisc18 = 0;
    std::uint32_t restoredDomain5Cmd = 0; // 0x80000511 (Safe) vs 0x80000011 (Bug S08-B4)
    bool domain5RestoredIntact = false;
    bool legacyDomain5RestoreCorruptedWitnessed = false; // S08-B4 witness
    bool scaler390AdlGuarded = false;                    // S08-B1 guard
    bool rollbackRestored = false;                       // RAII abort restore executed
    unsigned sampleCount = 0;
    std::uint64_t virtualDelayUs = 0;
    std::vector<double> features14; // 14 features pushed into this+0x110
};

struct R84IntelVfPlotResult {
    R84S08S09Status status;
    bool avx = false;
    R84IntelVfSampleTrace pass1;
    R84IntelVfSampleTrace pass2;
    std::uint64_t totalVirtualDelayUs = 0; // 2*8.0s + 8ms = 16,008,000 us
    std::vector<R84IntelVfPoint> curve;    // 16 points: 4000..5500 MHz step 100
    bool legacyUninitStackAccWitnessed = false; // S08-B5 witness
    std::string logText;
};

class R84IntelVfController {
public:
    static const std::uint32_t kMsrOcMailbox = 0x150u;
    static const std::uint32_t kMsrTurboRatio1Ad = 0x1ADu;
    static const std::uint32_t kMsrAtomRatio650 = 0x650u;
    static const std::uint32_t kOcCmdDomain0Read = 0x80000010u;
    static const std::uint32_t kOcCmdDomain0Write = 0x80000011u;
    static const std::uint32_t kOcCmdDomain5Read = 0x80000510u;
    static const std::uint32_t kOcCmdDomain5Write = 0x80000511u;
    static const std::uint32_t kOcCmdDomain2Read = 0x80000210u;
    static const std::uint32_t kOcCmdDomain2Write = 0x80000211u;
    static const std::uint32_t kOcCmdMiscRead = 0x80000018u;
    static const std::uint32_t kOcCmdMiscWrite = 0x80000019u;
    static const std::uint64_t kOcMailboxRunBusyMask = 0x8000000000000000ULL;
    static const int kMinVidClampMv = 950; // 0x3b6

    R84IntelVfController(R8LowLevelBus &bus,
                         R8EcTransport *ec,
                         R8SampleSource &sampler,
                         const R84IntelVfConfig &config = R84IntelVfConfig(),
                         R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);

    const char *windowTitle() const { return "Intel VF"; }
    R84S08S09Policy policy() const { return policy_; }
    bool sampled() const { return sampled_; }

    R84IntelVfSampleTrace runSamplePass();
    R84IntelVfPlotResult plotCurve(bool avx);

private:
    R84IntelVfSampleTrace sampleAdl();
    R84IntelVfSampleTrace samplePreAdl();
    int waitOcMailboxReady(std::uint64_t &replyOut, bool allowClockCancelBypass = false);
    int ocMailboxRead(std::uint32_t cmd, std::uint32_t &dataOut);
    int ocMailboxWrite(std::uint32_t cmd, std::uint32_t data, bool isRestore = false);

    R8LowLevelBus &bus_;
    R8EcTransport *ec_;
    R8SampleSource &sampler_;
    R84IntelVfConfig config_;
    R84S08S09Policy policy_;
    bool sampled_;
    int lastTrueVidMv_;
    int lastCurrentA_;
    int lastBaseFreqMhz_;
    int lastVrmLevel_;
    double lastVrmLlMohm_;
};

// ============================================================================
// S08 Class 4: hedt_query (Intel HEDT Query, 0x830470)
// ============================================================================

enum class R84HedtX2999Mode {
    Predict = 0,    // Read-only prediction + vid.csv export
    ReadAndSet = 1, // Live hardware write path (gated by armedForWrite)
    CheckBios = 2   // Read-only BIOS & ECRAM 45 audit
};

struct R84HedtQueryInputs {
    int p0FreqMhz = 4000;        // input[0]
    int p1FreqMhz = 3600;        // input[1]
    int targetFreqMhz = 4500;    // input[2]
    int coolerScore = 163;       // input[3]
    int numberCores = 10;        // input[4]
    int worstCoreVidMv = 1150;   // input[5]
    int avgCoreVidMv = 1100;     // input[6]
    int htEnabled = 1;           // input[7]: 1 = With HT, 0 = No HT
    int scalerIndex = 0;         // input[8]: 0..20 (scaler_combobox)
};

struct R84HedtOutputsResult {
    R84S08S09Status status;
    int coolerBoardClass = 0; // 0=cooler.csv, 1=cooler_R7e.csv, 2=cooler_strix.csv
    std::string coolerCsvRequested;
    bool legacyMissingHedtEqPrefixWitnessed = false; // S08-B6 witness
    int maxNonAvxMhz = 0;
    int maxAvxMhz = 0;
    int targetVoltageMv = 0;
    int spScore = 0;
    int resolvedCoolerScore = 0;
    std::string formattedOutput;
};

struct R84HedtVfCurveResult {
    R84S08S09Status status;
    std::string coolerCsvRequested;
    int coolerScore = 0;
    std::vector<std::pair<int, int>> vfPoints; // 15 points: 4000..5400 MHz -> mV
    std::string formattedOutput;
};

struct R84HedtX2999Context {
    std::string moboName = "ROG RAMPAGE VI EXTREME ENCORE";
    std::string cpuBrand = "Intel Core i9-10980XE";
    int logicalCpus = 36;
    int coreCount = 18;
    int avxOffsetLive = 2;
    std::vector<int> coreVidsMv;   // per-core VID samples (mV)
    std::vector<int> liveRatios;   // live per-core ratios
    std::vector<int> liveVoltsMv;  // live per-core voltages (mV)
    std::uint8_t ecRam45Actual = 0;
    std::uint8_t expectedBiosRecog = 0;
};

struct R84HedtX2999Result {
    R84S08S09Status status;
    R84HedtX2999Mode mode = R84HedtX2999Mode::Predict;
    int spScore = 0;
    int coolerScore = 0;
    int predictedAllCoreMhz = 0;
    int predictedAvxMhz = 0;
    int predictedAvxOffset = 0;
    int ratio2Core = 0;
    int ratio4Core = 0;
    int ratio8Core = 0;
    int ratioAllCore = 0;
    bool vidCsvWritten = false;
    bool writeBlockedBySafeGuard = false;
    unsigned hwWritesPerformed = 0;
    bool wroteMsr1Ad = false;
    bool wroteMsr1Ae = false;
    bool biosEcRam45Match = false;
    std::string outputDisplay;
    std::string biosAuditDisplay;
};

const std::vector<const char *> &r84HedtScalerItems();
int r84HedtSelectCoolerBoard(const std::string &mobo);
std::string r84HedtCoolerCsvPath(int boardClass, bool includeDirectoryPrefix);
// Exact ELF correctbiosrecog(cpuBrand) (0x4f1150..0x4f146d): 21 Intel X299 CPU SKUs + "0000" ES.
std::uint8_t r84HedtExpectedBiosRecog(const std::string &cpuBrand, int logicalCpus = 0);

// Exact ELF Getvalue::vreq (0x4f1a30) & Getvalue::percorefreq (0x4f1bd0) helpers.
int r84GetValueVreq(const std::vector<std::vector<double>> &vMat,
                    std::vector<std::vector<double>> &query,
                    int freqMhz,
                    int p0FreqMhz,
                    int worstCoreVidMv,
                    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);
int r84GetValuePerCoreFreq(const std::vector<std::vector<double>> &percoreMat,
                           std::vector<std::vector<double>> &query,
                           int p0FreqMhz,
                           int coreVidMv,
                           R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);

// Optional per-core write sink for hedt_query Mode 1 (throttledown, percoreoverride_en,
// powerlimit, iccmax, sorted tiered wrvoltage/wrratio/wr_to_adapt).
class R84HedtPerCoreSink {
public:
    virtual ~R84HedtPerCoreSink() = default;
    virtual int throttleDown() = 0;
    virtual int enablePerCoreOverride() = 0;
    virtual int setPowerLimit() = 0;
    virtual int setIccMax() = 0;
    virtual int writeCoreVoltage(int coreIdx, int voltMv, int ratio) = 0;
    virtual int writeCoreRatio(int coreIdx, int ratio) = 0;
    virtual int writeCoreToAdapt(int coreIdx) = 0;
};

class R84HedtQueryController {
public:
    static const std::uint32_t kMsrTurboRatio1Ad = 0x1ADu;
    static const std::uint32_t kMsrTurboRatio1Ae = 0x1AEu;
    static const std::uint32_t kMsrOcMailbox = 0x150u;

    R84HedtQueryController(R8CsvFileSource &csvSource,
                           R8LowLevelBus *bus = nullptr,
                           R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);

    const char *windowTitle() const { return "Intel HEDT Query"; }
    R84S08S09Policy policy() const { return policy_; }
    void setPerCoreSink(R84HedtPerCoreSink *sink) { perCoreSink_ = sink; }

    R84HedtOutputsResult getOutputs(const R84HedtQueryInputs &inputs,
                                    const std::string &moboName) const;
    R84HedtVfCurveResult checkVfs(const R84HedtQueryInputs &inputs,
                                  const std::string &moboName) const;
    void clearDisplays(std::string &outputDisplay, std::string &biosDisplay) const;

    R84HedtX2999Result runX2999(R84HedtX2999Mode mode,
                                const R84HedtQueryInputs &inputs,
                                const R84HedtX2999Context &ctx,
                                bool armedForWrite = false);

private:
    R8CsvFileSource &csv_;
    R8LowLevelBus *bus_;
    R84S08S09Policy policy_;
    R84HedtPerCoreSink *perCoreSink_;
};

// ============================================================================
// S08 Class 5: intel_client (Intel Client, 0x83f9f0)
// ============================================================================

struct R84IntelClientMeanResult {
    int error = 0;
    double nonAvxMean = 0.0;
    double avxMean = 0.0;
    bool emptyMeanGuarded = false;
    bool legacyEmptyMeanNanWitnessed = false;
};

// Mirrors intel_client::sortit(vector<double>&) (0x83ee10): computes arithmetic
// mean + 20.0 (does NOT sort!) with empty-vector NaN guard.
R84IntelClientMeanResult r84IntelClientSortit(
    const std::vector<double> &vidSamples,
    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);

struct R84IntelClientConfig {
    bool isAmd = false;
    bool isAdl = true;
    bool isRkl = false;
    bool hwpEnabled = true;
    std::string brandString = "Intel Core i9-12900K";
    int intelPrefix = 12;
    int intelSuffix = 1;
    int baseFreqMhz = 3200;
    int cacheRatio = 40;
    int pCoreCount = 8;
    int eCoreCount = 8;
    int logicalThreads = 24;
    double coolerScore = 163.0; // lineEdit default "163"
    double loadline = 4.0;      // lineEdit_2 default "4"
    std::array<int, 8> fused1Ad = {{52, 52, 50, 50, 49, 49, 49, 49}};
    std::array<int, 8> live1Ad = {{52, 52, 50, 50, 49, 49, 49, 49}};
    unsigned sampleCount = 100u; // big_loop samples Rd_vid() 100 times @ 2000 us
};

struct R84IntelClientGetResult {
    R84S08S09Status status;
    bool amdRejected = false;
    bool rollbackRestored = false;
    R84IntelClientMeanResult mean;
    int freq3CoreMhz = 0;
    int freq5CoreMhz = 0;
    int freq8CoreMhz = 0;
    int maxNonAvxMhz = 0;
    int maxAvxMhz = 0;
    int maxCacheMhz = 0;
    int aclo = 0;
    std::uint64_t virtualDelayUs = 0;
    std::vector<std::pair<int, int>> curveNonAvx; // 15 pts: 4000..5400 MHz
    std::vector<std::pair<int, int>> curveAvx;    // 15 pts: 4000..5400 MHz
    std::vector<std::pair<int, int>> curveCache;  // 15 pts: 4000..5400 MHz
    std::string formattedSummary;
};

struct R84IntelClientPlotResult {
    R84S08S09Status status;
    bool runGetFirstTriggered = false;
    std::vector<std::string> labels; // {"Predicted VMin","Frequency","Voltage","Non-AVX","AVX","Cache"}
    std::array<std::array<double, 4>, 3> axisBounds = {{
        {{0.0, 0.0, 0.0, 0.0}},
        {{0.0, 0.0, 0.0, 0.0}},
        {{0.0, 0.0, 0.0, 0.0}}
    }}; // {3800, 5700, 400, 2000} x 3
    std::vector<std::vector<std::pair<int, int>>> curves; // 3 curves
};

class R84IntelClientController {
public:
    static const std::size_t kMatrixCount = 12u;
    static const std::size_t kMatrixRows = 37u;
    static const std::size_t kMatrixCols = 15u;

    R84IntelClientController(R8LowLevelBus &bus,
                             R8SampleSource &sampler,
                             const R84IntelClientConfig &config = R84IntelClientConfig(),
                             R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);

    const char *windowTitle() const { return "Intel Client"; }
    R84S08S09Policy policy() const { return policy_; }
    std::size_t matrixCount() const { return matrices_.size(); }
    const std::vector<double> &vidSamples() const { return vidSamples_; }

    // Allows unit tests to inject deterministic piecewise-linear model matrices.
    int setMatrix(std::size_t index, const std::vector<std::vector<double>> &mat);

    R84S08S09Status checkPlatformSupported() const;
    R84IntelClientGetResult runGet();
    R84IntelClientPlotResult requestPlot() const;

private:
    void initDefaultMatrices();

    R8LowLevelBus &bus_;
    R8SampleSource &sampler_;
    R84IntelClientConfig config_;
    R84S08S09Policy policy_;
    std::vector<std::vector<std::vector<double>>> matrices_;
    std::vector<double> vidSamples_;
    std::vector<std::pair<int, int>> curveNonAvx_;
    std::vector<std::pair<int, int>> curveAvx_;
    std::vector<std::pair<int, int>> curveCache_;
};

// ============================================================================
// PART B -- R8.4-S09: 4 Bluetooth Remote Control Classes & Binary Wire Protocol
// ============================================================================

extern const char *const kR84BtServiceUuid;
extern const char *const kR84BtWindowTitle;
extern const char *const kR84BtSdpServiceName;
extern const char *const kR84BtSdpServiceDescription;
extern const char *const kR84BtSdpServiceProvider;
extern const char *const kR84BtNullAddress;

static const std::uint16_t kR84BtServiceClassSerialPort = 0x1101u;
static const std::uint16_t kR84BtBrowseGroupPublic = 0x1002u;
static const std::uint16_t kR84BtProtocolL2cap = 0x0100u;
static const std::uint16_t kR84BtProtocolRfcomm = 0x0003u;
static const std::uint16_t kR84BtProfileVersion = 0x0100u;
static const std::uint32_t kR84BtTimerIntervalMs = 500u;
static const std::uint32_t kR84BtTimerIntervalUs = 500000u;
static const std::size_t kR84BtOpcode0FrameBytes = 7724u;     // 0x1e2c
static const std::size_t kR84BtMaxTopologyCores = 512u;
static const std::uint8_t kR84BtMaxVrmRails = 19u;            // 0x13
static const std::size_t kR84BtMaxSafeReadChunkBytes = 4096u; // S09-B2 safe bound
static const std::size_t kR84BtMaxSafeFrameBytes = 16384u;    // Rejects >50KB attacks
static const std::size_t kR84BtLegacyReadChunkBytes = 50000u; // 0xc350 (Bug S09-B2)
static const std::size_t kR84BtLegacySend3Bytes = 20403u;     // 0x4fb3 (Bug S09-B4)

struct R8BtAdapterInfo {
    std::string address;
    std::string name;
};

struct R8BtServiceRecord {
    std::string deviceAddress;
    std::string deviceName;
    std::string serviceName;
    std::string serviceUuid;
    std::uint16_t rfcommPort = 0;
};

struct R8BtSdpRecord {
    std::string serviceUuid;
    std::string serviceName;
    std::string serviceDescription;
    std::string serviceProvider;
    std::uint16_t serviceClassUuid = kR84BtServiceClassSerialPort;
    std::uint16_t profileVersion = kR84BtProfileVersion;
    std::uint16_t browseGroupUuid = kR84BtBrowseGroupPublic;
    std::uint16_t l2capProtocolUuid = kR84BtProtocolL2cap;
    std::uint16_t rfcommProtocolUuid = kR84BtProtocolRfcomm;
    std::uint16_t rfcommPort = 0;
};

// Portable pure C++11 mockable Bluetooth transport seam (zero Qt / zero BlueZ).
class R8BluetoothTransport {
public:
    virtual ~R8BluetoothTransport() = default;
    virtual std::vector<R8BtAdapterInfo> listLocalAdapters() = 0;
    virtual int setDiscoverable(const std::string &addr, bool enable) = 0;
    virtual int startRfcommServer(const std::string &addr, const R8BtSdpRecord &sdp) = 0;
    virtual void stopRfcommServer() = 0;
    virtual int startDiscovery(const std::string &localAddr, const std::string &uuidFilter) = 0;
    virtual void stopDiscovery() = 0;
    virtual int connectClient(const R8BtServiceRecord &svc, std::uint32_t &sessionIdOut) = 0;
    virtual void disconnectClient(std::uint32_t sessionId) = 0;
    virtual int writeFrame(std::uint32_t sessionId,
                           const std::uint8_t *data,
                           std::size_t len) = 0;
};

// Exact Opcode 0..3 wire structures
struct R8BtCpuTopology {
    std::uint32_t logicalCores = 0;
    std::uint32_t physicalCores = 0;
    std::uint32_t amdCcdCount = 0;
    std::uint32_t amdCcxCount = 0;
    std::array<std::uint32_t, kR84BtMaxTopologyCores> coreIds;
    std::array<std::uint8_t, kR84BtMaxTopologyCores> isSmt;
    std::uint32_t groupCount = 0;
    std::uint32_t socketCount = 1;
    std::array<std::uint8_t, kR84BtMaxTopologyCores> groupMap;
    std::uint32_t numGroups = 1;
    std::array<std::uint32_t, kR84BtMaxTopologyCores> pcoreMap;
    std::array<std::uint32_t, kR84BtMaxTopologyCores> ecoreMap;
    bool isAmd = false;
    // AMD flags [0x1e1f..0x1e24]: {zen4, phx, t7a, t7b, shimada, granite}
    std::array<std::uint8_t, 6> amdFlags;
    // Intel flags [0x1e25..0x1e29]: {adl, rpl, arl, spr, gnr_sp}
    std::array<std::uint8_t, 5> intelFlags;
    std::uint8_t vrmPresent = 0;   // checkvrm()
    std::uint8_t vrmRailCount = 0; // <= 19 (0x13)

    R8BtCpuTopology();
};

struct R8BtCoreTelemetry {
    std::uint16_t freqMhz = 0;
    std::uint16_t effClkMhz = 0;
    std::uint16_t voltMv = 0;
    std::uint8_t tempC = 0;
    // When useIntelDts == true, tempC is derived from tccTempC - ((msr19c >> 16) & mask)
    // where mask is 0x7F in SafeHardwareWrite (S09-B6 fix) and 0xFE in FaithfulElfReplay.
    bool useIntelDts = false;
    std::uint32_t msr19c = 0;
    int tccTempC = 100;
};

struct R8BtVrmRail {
    std::uint16_t voltage;
    std::uint16_t current;
    std::uint16_t power;
    std::uint16_t temperature;

    R8BtVrmRail(std::uint16_t v = 0u,
                std::uint16_t i = 0u,
                std::uint16_t p = 0u,
                std::uint16_t t = 0u)
        : voltage(v), current(i), power(p), temperature(t) {}
};

struct R8BtCodecDiagnostics {
    bool zeroFreqDivGuarded = false;          // S09-B5
    bool legacyDtsMask0xFeWitnessed = false;  // S09-B6
    bool railCountCapped = false;
};

// VRM rail probe helper matching send_my_processor_cores (0x4f9f79..0x4fa123).
std::uint8_t r84BtProbeVrmRailCount(std::uint8_t ecRamFfBank4,
                                    const std::vector<std::uint16_t> &railTemps,
                                    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);

// Exact LE binary packet encoders & decoders (opcodes 0..3).
std::vector<std::uint8_t> encodeBtProcessorCoresPacket(
    const R8BtCpuTopology &topo,
    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite,
    R8BtCodecDiagnostics *diag = nullptr);
int decodeBtProcessorCoresPacket(const std::vector<std::uint8_t> &frame,
                                 R8BtCpuTopology &topoOut);

std::vector<std::uint8_t> encodeBtCoreUtilizationPacket(
    const std::vector<R8BtCoreTelemetry> &cores,
    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite,
    R8BtCodecDiagnostics *diag = nullptr);
int decodeBtCoreUtilizationPacket(const std::vector<std::uint8_t> &frame,
                                  std::vector<std::uint8_t> &utilOut);

std::vector<std::uint8_t> encodeBtCoreMonitorPacket(
    const std::vector<R8BtCoreTelemetry> &cores,
    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite,
    R8BtCodecDiagnostics *diag = nullptr);
int decodeBtCoreMonitorPacket(const std::vector<std::uint8_t> &frame,
                              std::vector<R8BtCoreTelemetry> &coresOut);

std::vector<std::uint8_t> encodeBtVrmPacket(
    const std::vector<R8BtVrmRail> &rails,
    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite,
    R8BtCodecDiagnostics *diag = nullptr);
int decodeBtVrmPacket(const std::vector<std::uint8_t> &frame,
                      std::vector<R8BtVrmRail> &railsOut);

// S09 Class 4: RemoteSelector2 -- pure C++11 RAII discovery & auto-activation
// (fixes S09-B8 QListWidgetItem leak).
class R84BtRemoteSelector {
public:
    struct DiscoveredEntry {
        std::string displayLabel; // "<deviceName> <serviceName>"
        R8BtServiceRecord service;
    };

    explicit R84BtRemoteSelector(R8BluetoothTransport &transport,
                                 const std::string &localAddress = kR84BtNullAddress);

    void setLocalAddress(const std::string &localAddress);
    const std::string &localAddress() const { return localAddress_; }

    int startDiscovery(const std::string &uuidFilter = kR84BtServiceUuid);
    void stopDiscovery();
    void reset();

    // Deduplicates by deviceAddress; auto-activates the very first service found.
    bool onServiceDiscovered(const R8BtServiceRecord &service);

    bool isDiscovering() const { return discovering_; }
    bool isFound() const { return found_; }
    bool isDone() const { return done_; }
    const R8BtServiceRecord &selectedService() const { return selectedService_; }
    const std::vector<DiscoveredEntry> &entries() const { return entries_; }
    std::size_t liveItemAllocations() const { return entries_.size(); }

private:
    R8BluetoothTransport &transport_;
    std::string localAddress_;
    bool discovering_;
    bool found_;
    bool done_;
    R8BtServiceRecord selectedService_;
    std::vector<DiscoveredEntry> entries_;
};

// S09 Class 3: ChatServer -- RFCOMM server & SDP registration
// (fixes S09-B2/B3/B4/B7).
class R84BtChatServer {
public:
    explicit R84BtChatServer(R8BluetoothTransport &transport,
                             R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);
    ~R84BtChatServer();

    static R8BtSdpRecord buildDefaultSdpRecord(std::uint16_t rfcommPort = 1u);

    int startServer(const std::string &localAddress, std::uint16_t rfcommPort = 1u);
    void stopServer();

    bool isRunning() const { return running_; }
    bool isSdpRegistered() const { return sdpRegistered_; }
    const R8BtSdpRecord &sdpRecord() const { return sdpRecord_; }
    const std::string &lastWarning() const { return lastWarning_; }

    void onClientConnected(std::uint32_t sessionId, const std::string &peerName);
    // S09-B7 safe disconnect: handles unknown/0/re-entrant sessionId without UB.
    bool onClientDisconnected(std::uint32_t sessionId, std::string *peerNameOut = nullptr);
    std::size_t connectedClientCount() const { return clients_.size(); }

    // S09-B2 bounded read validation (rejects oversized > kR84BtMaxSafeFrameBytes).
    int onBytesReceived(std::uint32_t sessionId,
                        const std::uint8_t *data,
                        std::size_t len,
                        std::uint16_t &opcodeOut,
                        bool *legacyOverflowWitnessed = nullptr);

    // S09-B3 & S09-B4 safe writes: exact len, no fixed stack buffer, no 0x4fb3 over-read.
    int sendTextMessage(const std::string &text);
    int sendBinaryMessage(const std::vector<std::uint8_t> &payload);
    int sendRawFrame(const std::uint8_t *data,
                     std::size_t len,
                     std::size_t *legacyReportedLenOut = nullptr);

private:
    struct PeerEntry {
        std::uint32_t sessionId = 0u;
        std::string peerName;
    };
    R8BluetoothTransport &transport_;
    R84S08S09Policy policy_;
    bool running_;
    bool sdpRegistered_;
    R8BtSdpRecord sdpRecord_;
    std::string lastWarning_;
    std::vector<PeerEntry> clients_;
};

// S09 Class 2: ChatClient -- RAII RFCOMM client session (fixes S09-B2/B3/B9).
class R84BtChatClient {
public:
    R84BtChatClient(R8BluetoothTransport &transport,
                    R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);
    ~R84BtChatClient();

    R84BtChatClient(const R84BtChatClient &) = delete;
    R84BtChatClient &operator=(const R84BtChatClient &) = delete;

    int startClient(const R8BtServiceRecord &service);
    void stopClient();

    bool isConnected() const { return connected_; }
    R84S08S09Policy policy() const { return policy_; }
    std::uint32_t sessionId() const { return sessionId_; }
    const std::string &peerName() const { return peerName_; }
    const std::string &peerAddress() const { return peerAddress_; }

    int onBytesReceived(const std::uint8_t *data,
                        std::size_t len,
                        std::uint16_t &opcodeOut,
                        bool *legacyOverflowWitnessed = nullptr);
    int sendTextMessage(const std::string &text);
    int sendBinaryMessage(const std::vector<std::uint8_t> &payload);
    int sendRawFrame(const std::uint8_t *data, std::size_t len);

private:
    R8BluetoothTransport &transport_;
    R84S08S09Policy policy_;
    bool connected_;
    std::uint32_t sessionId_;
    std::string peerName_;
    std::string peerAddress_;
};

// S09 Class 1: Chat -- Session Lifecycle, 500 ms FSM & Opcode 0..3 Dispatcher
// (fixes S09-B1..B9).
enum class R8BtSessionState {
    Idle,
    Discovering,
    ServiceReady,
    Connecting,
    Connected,
    Reconnecting,
    Closed
};

struct R8BtSessionConfig {
    bool discoverableOnSingleAdapter = false; // Configurable in Safe mode; ignored in Replay (>2 rule)
    std::uint16_t serverRfcommPort = 1u;
    std::uint32_t pollIntervalUs = kR84BtTimerIntervalUs;
};

struct R8BtTelemetryProvider {
    R8BtCpuTopology topology;
    std::vector<R8BtCoreTelemetry> cores;
    std::vector<R8BtVrmRail> vrmRails;
};

struct R8BtCloseResult {
    bool panelClosed = false;
    bool amClosedEmitted = false;
    bool requestsApplicationQuit = false;         // MUST be false in SafeHardwareWrite (S09-B1)
    bool legacyQuitOnCloseWitnessed = false;      // S09-B1 witness in FaithfulElfReplay
};

class R84BtRemoteSession {
public:
    R84BtRemoteSession(R8BluetoothTransport &transport,
                       R8Clock &clock,
                       const R8BtSessionConfig &config = R8BtSessionConfig(),
                       R84S08S09Policy policy = R84S08S09Policy::SafeHardwareWrite);
    ~R84BtRemoteSession();

    const char *windowTitle() const { return kR84BtWindowTitle; }
    R84S08S09Policy policy() const { return policy_; }
    R8BtSessionState state() const { return state_; }

    // Adapter enumeration, no-adapter null-address fallback, discoverable rule,
    // SDP server start, and initial 500 ms timer arm.
    int initialize();

    // Equivalent to Chat::newAdapterSelected (0x4fdc10).
    int selectAdapter(std::size_t adapterIndex);

    // Drives the 500 ms R8Clock reconnect / discovery / connect FSM.
    int tick();

    // Incoming events from transport / discovery.
    bool onServiceDiscovered(const R8BtServiceRecord &service);
    int onIncomingClientFrame(std::uint32_t sessionId,
                              const std::uint8_t *data,
                              std::size_t len,
                              const R8BtTelemetryProvider &telemetry,
                              std::vector<std::uint8_t> *responseOut = nullptr,
                              R8BtCodecDiagnostics *codecDiag = nullptr);
    int onClientDisconnected(std::uint32_t sessionId, const std::string &peerName);
    int onSocketError(std::uint32_t sessionId, const std::string &errorText);

    // Panel close event -- S09-B1: closes BT panel only, NEVER quits application!
    R8BtCloseResult closePanel();

    // Diagnostics & state inspection
    bool noAdapterFallbackUsed() const { return noAdapterFallback_; }
    bool discoverableRequested() const { return discoverableRequested_; }
    bool timerArmed() const { return timerArmed_; }
    const std::string &activeAdapterAddress() const { return activeAdapterAddr_; }
    const std::vector<R8BtAdapterInfo> &localAdapters() const { return localAdapters_; }
    const R84BtChatServer &server() const { return server_; }
    const R84BtRemoteSelector &selector() const { return selector_; }
    std::size_t activeClientCount() const { return clients_.size(); }
    std::size_t legacyLeakedClientCount() const { return legacyLeakedClients_; }
    std::uint32_t activeClientSessionId() const;
    const std::vector<std::string> &chatLog() const { return chatLog_; }
    bool legacyOverflowWitnessed() const { return legacyOverflowWitnessed_; }

private:
    R8BluetoothTransport &transport_;
    R8Clock &clock_;
    R8BtSessionConfig config_;
    R84S08S09Policy policy_;
    R8BtSessionState state_;
    std::vector<R8BtAdapterInfo> localAdapters_;
    std::string activeAdapterAddr_;
    bool noAdapterFallback_;
    bool discoverableRequested_;
    bool timerArmed_;
    std::uint64_t lastTickUs_;
    R84BtChatServer server_;
    R84BtRemoteSelector selector_;
    std::vector<std::unique_ptr<R84BtChatClient>> clients_;
    std::size_t legacyLeakedClients_;
    bool legacyOverflowWitnessed_;
    std::vector<std::string> chatLog_;
};

// ============================================================================
// PART C -- Modular Board Panel Registry Hooks (exact board_panel.cpp signature)
// ============================================================================

// Exact signature matching board_panel.cpp::findR8PanelAction:
//   using RegistryFn = PanelActionTable (*)();
PanelActionTable r84S08Actions(); // 5 actions (board = "global")
PanelActionTable r84S09Actions(); // 2 actions (board = "global")

} } // namespace octool::core
