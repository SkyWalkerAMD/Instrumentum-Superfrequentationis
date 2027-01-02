// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace octool { namespace core {

// Execution policy separating safe live product operations from exact original
// ELF behavioral witnesses (used in differential tests and offline captures).
enum class R8PanelPolicy {
    SafeHardwareWrite,
    FaithfulElfReplay
};

// ============================================================================
// 1. gpt_mb - Strix Halo Motherboard Tuning Panel Core
// ============================================================================

struct R8GptMbSnapshot {
    int error = 0;
    int resumeError = 0;
    std::string failedStep;
    bool strixHalo = true;

    // 7 VRM voltage rails (mV): vrm2825@0x42 (pages 0..2) + vrm2901@0x48 (pages 0..3)
    int vcoreMv = 0;      // label_8
    int vccdMv = 0;       // label_9
    int vsocMv = 0;       // label_10
    int vddioAMv = 0;     // label_11
    int vddioBMv = 0;     // label_12
    int memVddqAMv = 0;   // label_13
    int memVddqBMv = 0;   // label_14

    // VMax / VMin (mV): vrm2825@0x42 page 0 (0x24 / 0x2b)
    int vminMv = 0;       // label_42 (read 1st, published 2nd)
    int vmaxMv = 0;       // label_39 (read 2nd, published 1st)

    // 3 OCP limits (A): vrm2825@0x42 pages 0..2 (0x76 high byte, 2A / 1A / 0.5A per LSB)
    int vcoreOcpA = 0;    // label_28
    int vccdOcpA = 0;     // label_29
    int vsocOcpA = 0;     // label_30

    // 3 EC-SMBus 0x28 rails (mV)
    int dramVddAOffsetMv = 0; // label_50 (cmd 0x02, base 0, normal sign)
    int dramVddBOffsetMv = 0; // label_16 (cmd 0x03, base 0, normal sign)
    int rail1v8Mv = 1800;     // label_17 (cmd 0x01, base 1800, INVERTED bit-7 sign)

    std::uint8_t rawDramVddA = 0;
    std::uint8_t rawDramVddB = 0;
    std::uint8_t raw1v8 = 0;

    // Diagnostic witnesses for legacy_quirks
    bool vrm2901VddioAInactive = false;
    bool vrm2901VddioBInactive = false;
    bool vrm2901EcStopLeakWitnessed = false;
};

struct R8GptMbVoltageEdits {
    std::string vcore;          // lineEdit
    std::string vccd;           // lineEdit_2
    std::string vsoc;           // lineEdit_3
    std::string vddioA;         // lineEdit_4
    std::string vddioB;         // lineEdit_5
    std::string memVddqA;       // lineEdit_6
    std::string memVddqB;       // lineEdit_7
    std::string dramVddAOffset; // lineEdit_8
    std::string dramVddBOffset; // lineEdit_9
    std::string rail1v8;        // lineEdit_15
};

struct R8GptMbOcpEdits {
    std::string vcoreOcp; // lineEdit_12
    std::string vccdOcp;  // lineEdit_13
    std::string vsocOcp;  // lineEdit_14
};

struct R8GptMbVLimitEdits {
    std::string vmax; // lineEdit_20
    std::string vmin; // lineEdit_19
};

struct R8GptMbApplyResult {
    int error = 0;
    int resumeError = 0;
    unsigned writesAttempted = 0;
    std::string invalidControl;
    std::string detail;
    bool showsDialog = false;
    std::string dialogTitle;
    std::string dialogText;
    bool legacyNegativeOffsetLost = false;
    R8GptMbSnapshot snapshot;
};

// Pure codec helpers for gpt_mb EC-SMBus device 0x28 & VRM math
int r8GptDecodeDramOffsetByte(std::uint8_t raw);
std::uint8_t r8GptEncodeDramOffsetMv(int offsetMv, R8PanelPolicy policy);
int r8GptDecode1v8Byte(std::uint8_t raw);
std::uint8_t r8GptEncode1v8Mv(int mv, R8PanelPolicy policy);

class R8GptMbController {
public:
    static constexpr std::uint8_t kVrm2825Addr = 0x42;
    static constexpr std::uint8_t kVrm2901Addr = 0x48;
    static constexpr std::uint8_t kEcAuxAddr   = 0x28;

    R8GptMbController(R8EcTransport *ec,
                      R8SmbusI2cTransport *ecSmbus,
                      bool strixHalo = true,
                      R8PanelPolicy policy = R8PanelPolicy::SafeHardwareWrite);

    bool strixHalo() const { return strixHalo_; }
    R8PanelPolicy policy() const { return policy_; }

    // Runs optional startup probe side-effect (is_device_ecsmb(0x42)) when desired.
    R8BusProbeStatus probeVrm1Presence(R8BusStatus *diag = nullptr);

    // Exact 12-step refresh order matching gpt_mb::refresh().
    R8GptMbSnapshot refresh();

    // Button handlers: pushButton, pushButton_2, pushButton_5.
    R8GptMbApplyResult applyVoltages(const R8GptMbVoltageEdits &edits);
    R8GptMbApplyResult applyOcp(const R8GptMbOcpEdits &edits);
    R8GptMbApplyResult applyVLimits(const R8GptMbVLimitEdits &edits);

private:
    int vrm2825ReadRailMv(std::uint8_t page, int &outMv, int &resumeErr);
    int vrm2825WriteRailMv(std::uint8_t page, int mv, int &resumeErr);
    int vrm2825ReadOcpA(std::uint8_t page, int &outA, int &resumeErr);
    int vrm2825WriteOcpA(std::uint8_t page, int amps, int &resumeErr);
    int vrm2825ReadVMinMv(int &outMv, int &resumeErr);
    int vrm2825ReadVMaxMv(int &outMv, int &resumeErr);
    int vrm2825WriteVMinMv(int mv, int &resumeErr);
    int vrm2825WriteVMaxMv(int mv, int &resumeErr);

    int vrm2901ReadRailMv(std::uint8_t page, int &outMv, bool &inactiveGate,
                          bool &ecLeakWitnessed, int &resumeErr);
    int vrm2901WriteRailMv(std::uint8_t page, int mv, int &resumeErr);

    int stopEcVrm2825();
    int startEcVrm();

    R8EcTransport *ec_;
    R8SmbusI2cTransport *ecSmbus_;
    bool strixHalo_;
    R8PanelPolicy policy_;
};

// ============================================================================
// 2. nvl_mb3 - Nova Lake Dual-Mode (mode 3 vs mode 0) Motherboard Tuning Core
// ============================================================================

enum class R8NvlMb3Mode {
    Invalid = -1,
    EcSmbus = 0,          // checkvrm() == 0x17: vrm3701(0) + ECSMB
    NvlI2cAndMbSmb = 3    // MB_SMB::valid_address(0x20): vrm3701(3) + MB_SMB
};

struct R8NvlMb3WidgetMeta {
    const char *objectName;
    const char *role;
    const char *caption;
    bool hiddenInNvlMb3;
};

// Shared across BOTH mode == 3 and mode == 0 (identical 13 hidden widgets; line_2 stays visible).
const std::vector<const char *> &r8NvlMb3HiddenWidgetNames();
const std::vector<R8NvlMb3WidgetMeta> &r8NvlMb3WidgetMetadata();
bool r8NvlMb3IsWidgetHidden(const std::string &objectName, int mode);

enum class R8NvlAuxRailId : std::size_t {
    VnnAon = 0,     // (0x20, 1) base 770,  INVERTED bit-7 sign
    Vccio,          // (0x20, 2) base 1250, INVERTED bit-7 sign
    McVolt,         // (0x20, 3) base 1100, normal sign
    Rail1v8Cpu,     // (0x22, 1) base 1800, normal sign
    Rail1v8Quiet,   // (0x22, 2) base 1800, normal sign
    Rail1v8Soc,     // (0x22, 3) base 1800, normal sign
    Rail0v85,       // (0x2a, 1) base 850,  normal sign
    Rail1v8A,       // (0x2a, 2) base 1800, normal sign
    Rail1v25,       // (0x2a, 3) base 1250, normal sign
    Count
};

struct R8NvlAuxRailSpec {
    R8NvlAuxRailId id;
    const char *name;
    const char *editName;
    const char *labelName;
    std::uint8_t address;
    std::uint8_t command;
    int baseMv;
    bool invertedSignBit;
    int safeMinMv;
    int safeMaxMv;
    int legacyPushButtonMaxMv; // -1 = unclamped in original pushButton
    int legacyLoadProfileMaxMv; // -1 = unclamped in original Load Profile
};

const std::array<R8NvlAuxRailSpec, 9> &r8NvlAuxRailSpecs();
int r8NvlDecodeAuxByte(R8NvlAuxRailId id, std::uint8_t raw);
std::uint8_t r8NvlEncodeAuxMv(R8NvlAuxRailId id, int mv,
                              R8PanelPolicy policy, bool isLoadProfile = false);
// Witness oracle for original Save Profile bug on (0x20,1) VNNAON & (0x20,2) VCCIO:
// tests ((raw & 0x7f) >= 13) instead of ((raw & 0x80) != 0).
int r8NvlDecodeLegacyBuggyVroInvertedRail(std::uint8_t raw, int baseMv);

struct R8NvlMb3LabelEntry {
    const char *objectName;
    const char *caption;
    std::string text;
    bool hidden;
    bool readError;
};

struct R8NvlMb3Snapshot {
    int error = 0;
    int resumeError = 0;
    std::string failedStep;
    int rawMode = -1;
    R8NvlMb3Mode mode = R8NvlMb3Mode::Invalid;

    // 8 VRM3701 values
    int vcoreMv = 0;       // label_8
    int vccsaMv = 0;       // label_9
    int gtMv = 0;          // label_34
    int vcoreOffsetMv = 0; // label_43
    int vcoreLl = 1;       // label_20
    int vccsaLl = 1;       // label_21
    int vcoreOcpA = 0;     // label_22
    int vccsaOcpA = 0;     // label_23

    // 9 Aux rail values (indexed by R8NvlAuxRailId)
    std::array<int, 9> auxMv{{770, 1250, 1100, 1800, 1800, 1800, 850, 1800, 1250}};
    std::array<std::uint8_t, 9> auxRaw{{0, 0, 0, 0, 0, 0, 0, 0, 0}};
    std::array<int, 9> auxErrors{{0, 0, 0, 0, 0, 0, 0, 0, 0}};

    // Exact 19-label output sequence matching nvl_mb3::refresh()
    std::vector<R8NvlMb3LabelEntry> labels;

    bool rdoffEcStopLeakWitnessed = false;
};

struct R8NvlMb3VoltageEdits {
    std::string vcore;      // lineEdit
    std::string gt;         // lineEdit_16
    std::string vccsa;      // lineEdit_2
    std::string vccio;      // lineEdit_3
    std::string rail1v8Cpu; // lineEdit_4
    std::string rail1v8Soc; // lineEdit_5
    std::string rail1v8Quiet; // lineEdit_6
    std::string vnnaon;     // lineEdit_7
    std::string vnnQuietHidden; // lineEdit_12 (hidden dead read)
    std::string mcVolt;     // lineEdit_13
    std::string rail1v8A;   // lineEdit_14
    std::string rail0v85;   // lineEdit_17
    std::string rail1v25;   // lineEdit_15
    std::string vccioQuietHidden; // lineEdit_18 (hidden dead read)
};

struct R8NvlMb3TuningEdits {
    std::string vcoreOffset; // lineEdit_21
    std::string vcoreLl;     // lineEdit_8
    std::string vccsaLl;     // lineEdit_9
    std::string vcoreOcp;    // lineEdit_10
    std::string vccsaOcp;    // lineEdit_11
};

struct R8NvlMb3ApplyResult {
    int error = 0;
    int resumeError = 0;
    unsigned writesAttempted = 0;
    std::string invalidControl;
    std::string detail;
    bool showsDialog = false;
    std::string dialogTitle;
    std::string dialogText;
    bool legacyGtLoop0BugWitnessed = false;
    bool legacyZeroAutoOverrideBugWitnessed = false;
    bool legacyOutOfRangePrevented = false;
    R8NvlMb3Snapshot snapshot;
};

struct R8NvlMb3VroProfile {
    static constexpr std::size_t kRowCount = 14;
    std::array<double, kRowCount> rows{{
        0.0, 0.0, 770.0, 770.0, 1.0, 1250.0, 1800.0,
        1800.0, 1800.0, 1800.0, 1100.0, 1800.0, 850.0, 1250.0
    }};
};

struct R8NvlMb3VroParseResult {
    int error = 0;
    std::string detail;
    std::size_t parsedRows = 0;
    R8NvlMb3VroProfile profile;
};

std::string r8NvlFormatVroCsv(const R8NvlMb3VroProfile &profile);
R8NvlMb3VroParseResult r8NvlParseVroCsv(const std::string &csvText);

class R8NvlMb3Controller {
public:
    static constexpr std::uint8_t kVrm3701Addr = 0x40;

    // Transport pointers:
    // - mode == 3: requires nvlI2c (VRM3701) AND mbSmb (aux 0x20/0x22/0x2a).
    // - mode == 0: requires ec (stopec/startec) AND ecSmbus (VRM3701 + aux).
    // - any other mode: cleanly rejected (isValid() == false, returns -EINVAL, NEVER derefs null).
    R8NvlMb3Controller(int rawMode,
                       R8EcTransport *ec,
                       R8SmbusI2cTransport *nvlI2c,
                       R8SmbusI2cTransport *mbSmb,
                       R8SmbusI2cTransport *ecSmbus,
                       R8PanelPolicy policy = R8PanelPolicy::SafeHardwareWrite);

    bool isValid() const { return valid_; }
    int initError() const { return initError_; }
    int rawMode() const { return rawMode_; }
    R8NvlMb3Mode mode() const { return mode_; }
    R8PanelPolicy policy() const { return policy_; }

    // Runs mode-specific VRM3701 init (mode 0 runs vrm2308 0xef/0x24/0x64 + page 0;
    // mode 3 skips 0xef/0x24/0x64 and writes page 0 only).
    int initializeVrm(int *resumeErrorOut = nullptr);

    // Direct WR_Byte / RD_Byte dispatchers (MB_SMB in mode 3, ECSMB in mode 0).
    int readAuxByte(std::uint8_t address, std::uint8_t command, std::uint8_t &out);
    int writeAuxByte(std::uint8_t address, std::uint8_t command, std::uint8_t value);

    // Exact 8-VRM + 9-Aux + 19-label refresh.
    R8NvlMb3Snapshot refresh();

    // All 5 buttons:
    R8NvlMb3ApplyResult applyVoltages(const R8NvlMb3VoltageEdits &edits); // pushButton
    R8NvlMb3ApplyResult applyTuning(const R8NvlMb3TuningEdits &edits);    // pushButton_2
    int saveProfileCsv(std::string &outCsv, std::string *detailOut = nullptr); // pushButton_3
    R8NvlMb3ApplyResult loadProfileCsv(const std::string &csvText);       // pushButton_4
    int onPushButton5NoOp() const;                                        // pushButton_5 (hidden no-op)

private:
    R8SmbusI2cTransport *vrmTransport() const;
    R8SmbusI2cTransport *auxTransport() const;
    bool usesEcArbitration() const { return mode_ == R8NvlMb3Mode::EcSmbus; }

    int vrmSetLoopUnlocked(std::uint8_t page);
    int vrmReadRailMv(std::uint8_t loop, int &outMv, int &resumeErr);
    int vrmWriteRailMv(std::uint8_t requestedLoop, int mv, bool &loop0BugWitness, int &resumeErr);
    int vrmWriteOffsetMv(std::uint8_t loop, int offsetMv, int &resumeErr);
    int vrmReadOffsetMv(int &outMv, bool &ecLeakWitness, int &resumeErr);
    int vrmReadLl(std::uint8_t page, bool isVccsa, int &outLevel, int &resumeErr);
    int vrmWriteLl(std::uint8_t page, bool isVccsa, int level, int &resumeErr);
    int vrmReadOcpA(std::uint8_t page, int &outA, int &resumeErr);
    int vrmWriteOcpA(std::uint8_t page, int amps, int &resumeErr);

    int rawMode_;
    R8NvlMb3Mode mode_;
    bool valid_;
    int initError_;
    R8EcTransport *ec_;
    R8SmbusI2cTransport *nvlI2c_;
    R8SmbusI2cTransport *mbSmb_;
    R8SmbusI2cTransport *ecSmbus_;
    R8PanelPolicy policy_;
};

// ============================================================================
// 3. NVLPressureChart ("Mount Compass", 8-sensor) + Old PressureChart (4-corner)
// ============================================================================

struct R8RgbColor {
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
    constexpr R8RgbColor() : r(0), g(0), b(0) {}
    constexpr R8RgbColor(std::uint8_t red, std::uint8_t green, std::uint8_t blue)
        : r(red), g(green), b(blue) {}
};

inline bool operator==(const R8RgbColor &a, const R8RgbColor &b) {
    return a.r == b.r && a.g == b.g && a.b == b.b;
}
inline bool operator!=(const R8RgbColor &a, const R8RgbColor &b) {
    return !(a == b);
}

// Base 4-stop linear RGB interpolation (prior to QColor::lighter(108))
R8RgbColor r8PressureWarmthBaseColor(int value, bool nvlMode = true);
// Full warmthColor matching Qt5 QColor(r,g,b).lighter(108) HSV math
R8RgbColor r8PressureWarmthColor(int value, bool nvlMode = true);

struct R8PressureRefLine {
    int percent;
    const char *label;
};

struct R8PressureGradientStop {
    double position; // 0.0 = top (100%), 1.0 = bottom (0%)
    R8RgbColor color;
    constexpr R8PressureGradientStop(double pos = 0.0, R8RgbColor c = R8RgbColor())
        : position(pos), color(c) {}
};

const std::array<const char *, 8> &r8NvlPressureSensorNames();
const std::array<std::uint8_t, 8> &r8NvlPressureEcOffsets();
const std::array<R8PressureRefLine, 5> &r8NvlPressureRefLines();
const std::array<R8PressureGradientStop, 5> &r8NvlPressureGradientStops(R8PanelPolicy policy = R8PanelPolicy::SafeHardwareWrite);
bool r8NvlPressureIsUnpopulatedSentinel(const std::uint8_t raw[8]);

struct R8NvlPressureFrame {
    std::array<int, 8> barValues{{0, 0, 0, 0, 0, 0, 0, 0}};
    std::array<int, 8> displayValues{{0, 0, 0, 0, 0, 0, 0, 0}};
    std::array<bool, 8> valid{{false, false, false, false, false, false, false, false}};
    std::array<R8RgbColor, 8> colors{};
    bool stale = false;
    int lastError = 0;
    std::uint64_t flushCount = 0;
    std::uint64_t lastFlushUs = 0;
};

class R8NvlPressureEngine {
public:
    static constexpr std::uint8_t kEcBank = 2;
    static constexpr std::uint32_t kPollIntervalUs = 100000; // 100 ms
    static constexpr std::uint64_t kDefaultStaleTimeoutUs = 1000000; // 1000 ms

    explicit R8NvlPressureEngine(std::uint64_t staleTimeoutUs = kDefaultStaleTimeoutUs);

    void setStaleTimeoutUs(std::uint64_t timeoutUs) { staleTimeoutUs_ = timeoutUs; }
    std::uint64_t staleTimeoutUs() const { return staleTimeoutUs_; }

    // Models pm0_monitor(int index, int percent): buffers index 0..7 and
    // atomically flushes all 8 bars/displayValues/colors when index == 7.
    // Returns true on batch flush (index == 7), false otherwise or if out-of-range.
    bool onSample(int index, int rawPercent, std::uint64_t timestampUs = 0);

    // Executes one cancelable 8-sensor sweep over EC bank 2 offsets 0x0b..0x12.
    // On any EC error, clears stale values and returns negative errno immediately.
    // On cancellation, returns -ECANCELED immediately without hanging.
    int pollOnce(R8EcTransport &ec,
                 R8Clock &clock,
                 const std::atomic<bool> *cancel = nullptr,
                 const std::function<void(int, int)> &onDone = nullptr);

    // Cooperative 100ms sleep split into short cancellable slices.
    int waitPollInterval(R8Clock &clock,
                         const std::atomic<bool> *cancel = nullptr,
                         std::uint32_t intervalUs = kPollIntervalUs,
                         std::uint32_t sliceUs = 10000) const;

    // Checks elapsed time since last successful flush; clears values on timeout.
    bool checkStale(std::uint64_t nowUs);

    // Explicitly clears bars & display values on fault/timeout.
    void clearStaleValues(int errorCode);

    const R8NvlPressureFrame &frame() const { return frame_; }
    unsigned consecutiveErrors() const { return consecutiveErrors_; }

private:
    std::array<int, 8> rawBuffer_{{0, 0, 0, 0, 0, 0, 0, 0}};
    R8NvlPressureFrame frame_;
    std::uint64_t staleTimeoutUs_;
    bool hasEverFlushed_ = false;
    unsigned consecutiveErrors_ = 0;
};

// Old 4-corner EC_FORCE_SENSOR compatibility (bank 3 big-endian + LED mode bank 1 0xa0)
enum class R8OldForceLedMode {
    Combined = 0,
    Blinking = 1,
    Brightness = 2,
    Disabled = 3
};

struct R8OldForceCornerReading {
    const char *name = "";
    std::uint16_t raw16 = 0;
    std::int64_t microvolts = 2400000;
    int millivolts = 2400;
    int rawGfPerCm2 = 0; // Exact unclamped polynomial ((uV^2*533325/1e6) - 3298000*uV + 5097855930341) / 520000
    int gfPerCm2 = 0;    // Clamped >= 0 in SafeHardwareWrite; equals rawGfPerCm2 in FaithfulElfReplay
    int barPercent = 100;
    R8RgbColor color{};
};

struct R8OldForceSensorSnapshot {
    int error = 0;
    std::array<R8OldForceCornerReading, 4> corners{};
    R8OldForceLedMode ledMode = R8OldForceLedMode::Combined;
    std::uint8_t rawLedMode = 0;
};

const std::array<const char *, 4> &r8OldForceSensorNames();
const std::array<R8PressureRefLine, 5> &r8OldForcePressureRefLines();
R8OldForceCornerReading r8OldForceDecodeRaw16(std::size_t cornerIndex,
                                              std::uint16_t raw16,
                                              R8PanelPolicy policy = R8PanelPolicy::SafeHardwareWrite);
R8OldForceSensorSnapshot r8OldForceReadSnapshot(R8EcTransport &ec,
                                                R8PanelPolicy policy = R8PanelPolicy::SafeHardwareWrite);
int r8OldForceWriteLedMode(R8EcTransport &ec, R8OldForceLedMode mode);

// ============================================================================
// 4. Offline Capture Registry Hook (board_panel_registry.h)
// ============================================================================

PanelActionTable r8NewPanelsActions();

} } // namespace octool::core
