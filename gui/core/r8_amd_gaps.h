// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "amd_pm.h"
#include "board_panel_registry.h"
#include "r8_hw_transport.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace octool { namespace core {

// ---------------------------------------------------------------------------
// Execution Mode: Safe Live Hardware vs Faithful Linux R8 ELF Replay
// ---------------------------------------------------------------------------
enum class R8AmdExecMode {
    // Default for live hardware: strict input validation, fixed legacy bugs,
    // finite poll bounds, RAII EC arbitration, explicit error propagation.
    SafeHardwareWrite,
    // Offline audit/parity mode: reproduces verified Linux R8 ELF quirks and
    // legacy bugs while keeping every poll/retry loop finite via R8EcLimits.
    FaithfulElfReplay
};

// ---------------------------------------------------------------------------
// Direct-Port EC Transport (New Linux ELF 0x66/0x62 + wait_free + wait_obf)
// ---------------------------------------------------------------------------
struct R8AmdEcPortConfig {
    R8EcLimits limits;
    unsigned maxReadAttempts = 5;        // Bounds EC::Rd_ECRAM retry loop (ELF 0x4c2ae8 was infinite)
    unsigned maxSmbusPolls = 52;         // Bounds EC-SMBus bank 0 poll loop (0..51)
    unsigned maxLegacySmbusRestarts = 2; // Bounds poll-50 restart quirk in FaithfulElfReplay
    std::uint32_t obfDelayUs = 30;       // Matches EC::wait_obf usleep(30)
    std::uint32_t smbusPollDelayUs = 100;// Matches EC-SMBus usleep(100)
    R8AmdExecMode mode = R8AmdExecMode::SafeHardwareWrite;
};

struct R8AmdEcPortStats {
    unsigned waitFreePolls = 0;
    unsigned waitObfPolls = 0;
    unsigned readRetries = 0;
    unsigned smbusPolls = 0;
    unsigned smbusLegacyRestarts = 0;
    bool smbusTimedOut = false;
};

// Portable direct-port 0x66/0x62 EC RAM + EC-I2C transport layered over
// R8LowLevelBus. Never replicates the infinite spin in EC::wait_free (0x4c1680)
// or the infinite OBF retry loop in EC::Rd_ECRAM (0x4c2ae8).
class R8AmdEcPortClient final : public R8EcTransport {
public:
    explicit R8AmdEcPortClient(R8LowLevelBus &bus,
                               const R8AmdEcPortConfig &config = R8AmdEcPortConfig());

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override;
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override;
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override;
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override;
    int stopEc() override;
    int startEc() override;
    int readEcI2c(std::uint8_t addr, std::uint8_t reg,
                  std::uint8_t *buf, std::size_t len) override;
    int writeEcI2c(std::uint8_t addr, std::uint8_t reg,
                   const std::uint8_t *buf, std::size_t len) override;

    const R8AmdEcPortStats &stats() const { return stats_; }
    void resetStats() { stats_ = R8AmdEcPortStats(); }

private:
    int waitFree();
    int waitObf(std::uint8_t &out);
    int selectBank(std::uint8_t bank);
    int pollBank0Smbus(std::uint8_t &statusOut, bool &restartRequested);

    R8LowLevelBus &bus_;
    R8AmdEcPortConfig config_;
    R8AmdEcPortStats stats_;
};

// ---------------------------------------------------------------------------
// EC-Proxied SMBus/I2C Helper (EC Bank 0 Mailbox: opcodes 0x06..0x0b, 0x30/0x31)
// ---------------------------------------------------------------------------
struct R8AmdEcSmbusStats {
    unsigned totalPolls = 0;
    unsigned legacyPoll50Restarts = 0;
    unsigned timeoutCount = 0;
    std::uint8_t lastStatus = 0;
};

class R8AmdEcSmbusClient {
public:
    R8AmdEcSmbusClient(R8EcTransport &ec, R8Clock &clock,
                       R8AmdExecMode mode = R8AmdExecMode::SafeHardwareWrite,
                       unsigned maxPolls = 52,
                       std::uint32_t pollDelayUs = 100,
                       unsigned maxLegacyRestarts = 2);

    int probeDevice(std::uint8_t addr, bool &present, std::uint8_t &rawStatus);
    int writeByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t value);
    int readByte(std::uint8_t addr, std::uint8_t reg, std::uint8_t &out);
    int writeWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t value);
    int readWord(std::uint8_t addr, std::uint8_t reg, std::uint16_t &out);
    int writeBlock(std::uint8_t addr, std::uint8_t reg,
                   const std::uint8_t *data, std::size_t len);
    int writeI2cCmd(std::uint8_t addr, std::uint8_t reg,
                    const std::uint8_t *data, std::size_t len);

    const R8AmdEcSmbusStats &stats() const { return stats_; }
    void resetStats() { stats_ = R8AmdEcSmbusStats(); }

private:
    int pollCompletion(std::uint8_t &statusOut, bool &restartRequested);

    R8EcTransport &ec_;
    R8Clock &clock_;
    R8AmdExecMode mode_;
    unsigned maxPolls_;
    std::uint32_t pollDelayUs_;
    unsigned maxLegacyRestarts_;
    R8AmdEcSmbusStats stats_;
};

// ---------------------------------------------------------------------------
// Shared TR5 Load-Line Lookup Tables (Verified against Linux R8 ELF)
// ---------------------------------------------------------------------------
// CSWTCH.283 (0x1648850): vrm192c::wr_ll_tr5 / wr_ll2_tr5 / vrm1929::wr_ll_tr5
std::uint16_t r8Tr5LoadlineWordCswtch283(unsigned level);
// CSWTCH.14322: vrm1928(0x40)::wr_ll2
std::uint16_t r8Tr5LoadlineWordVrm1928(unsigned level);
// vrm1929(0x6c)::wr_ll (standard non-tr5 table)
std::uint16_t r8Tr5LoadlineWordVrm1929(unsigned level);

// ---------------------------------------------------------------------------
// WRX90E / TRX50 Named Panel (tr5_mb2): pushButton & pushButton_2
// ---------------------------------------------------------------------------
struct R8Tr5FieldEvent {
    std::string control;
    std::string label;
    std::string target;
    bool blocked = false;
    std::string blocker;
    std::uint32_t encodedValue = 0;
    int error = 0;
};

struct R8Tr5Mb2FirstRequest {
    std::map<std::string, std::string> edits; // Original QLineEdit object names
    bool enableChecked = false;
};

struct R8Tr5Mb2FirstResult {
    int error = 0;
    std::string detail;
    bool appliedModalShown = false;
    bool refreshCalled = false;
    bool pushButton7BoundOnLinuxR8 = false; // Linux R8 qt_static_metacall has 4 slots only
    std::uint8_t enable5cAfter = 0;
    std::uint8_t enable5dAfter = 0;
    std::vector<R8Tr5FieldEvent> fieldEvents;
};

struct R8Tr5Mb2SecondResult {
    int error = 0;
    int resumeError = 0;
    std::string detail;
    std::array<std::uint8_t, 2> addresses{{0x88, 0xa0}};
    bool appliedModalShown = false;
    bool refreshCalled = false;
    std::vector<R8Tr5FieldEvent> fieldEvents;
};

class R8Tr5Mb2Controller {
public:
    R8Tr5Mb2Controller(R8EcTransport &ec, R8Clock &clock,
                       bool probe6c = false,
                       R8AmdExecMode mode = R8AmdExecMode::SafeHardwareWrite);

    R8Tr5Mb2FirstResult applyFirst(const R8Tr5Mb2FirstRequest &request);
    R8Tr5Mb2SecondResult applySecond(const std::string &vcore0LlText,
                                     const std::string &vcore1LlText);

    std::array<std::uint8_t, 2> loadlineAddresses() const;

private:
    R8EcTransport &ec_;
    R8Clock &clock_;
    bool probe6c_;
    R8AmdExecMode mode_;
};

// ---------------------------------------------------------------------------
// WRX90E rw_ecram Write UI (lineEdit, lineEdit_2, pushButton_2)
// ---------------------------------------------------------------------------
struct R8RwEcramState {
    bool firstValueArmed = true; // [this+0x30]
    std::uint32_t offsetU32 = 0; // [this+0x34]
    std::int32_t cachedBank = 0; // [this+0x44]
    bool timerConnected = true;
    bool timerRunning = true;
    std::uint32_t timerIntervalMs = 2000;
};

struct R8RwEcramWriteResult {
    int error = 0;
    std::string detail;
    std::string emptyShortCircuitWidget; // "lineEdit", "lineEdit_2", or "lineEdit_3"
    bool ecWriteIssued = false;
    bool timerDisconnected = false;
    bool timerReconnected = false;
    std::uint32_t timerRestartedMs = 0;
    bool immediateRefreshCalled = false; // Always false: original waits for next 2000ms tick
    std::string modalTitle;
    std::string modalText;
    bool modalIsWarning = false;
    bool offsetHexOk = false;
    bool valueHexOk = false;
    bool bankHexOk = false;
    std::uint32_t parsedOffsetU32 = 0;
    std::uint32_t parsedValueU32 = 0;
    std::uint32_t parsedBankU32 = 0;
    std::uint8_t wireBank = 0;
    std::uint8_t wireOffset = 0;
    std::uint8_t wireValue = 0;
    R8RwEcramState stateAfter;
};

class R8RwEcramController {
public:
    explicit R8RwEcramController(R8EcTransport &ec,
                                 R8AmdExecMode mode = R8AmdExecMode::SafeHardwareWrite,
                                 std::uint8_t maxBank = 0xff);

    // In SafeHardwareWrite, explicitWriteAuthorized must be true before any raw
    // EC RAM write is permitted; returns -EACCES with 0 writes otherwise.
    R8RwEcramWriteResult clickWrite(const std::string &offsetHexText,
                                    const std::string &valueHexText,
                                    const std::string &bankHexText,
                                    bool explicitWriteAuthorized = true);

    // Simulates the next 2000ms refreshit() tick to observe the legacy
    // first_value_armed quirk that clobbers lineEdit_2 with EC cell 0x00 hex.
    bool simulateRefreshTick(std::uint8_t cell00Value, std::string &lineEdit2TextOut);

    const R8RwEcramState &state() const { return state_; }
    void setState(const R8RwEcramState &state) { state_ = state; }

private:
    R8EcTransport &ec_;
    R8AmdExecMode mode_;
    std::uint8_t maxBank_;
    R8RwEcramState state_;
};

// ---------------------------------------------------------------------------
// WRX90E mbec-1405/* Firmware-Open Diagnostic Records (4 Items, Read-Only)
// ---------------------------------------------------------------------------
struct R8Mbec1405BoundaryRecord {
    std::string gapId;
    std::string title;
    std::string verifiedStaticEvidence;
    std::string openBoundaryReason;
    bool resolved = false;
    bool newElfEvidenceAdded = false;
    bool externalCapsulePresent = false;
    bool physicalPinAndUnitVerified = false;
    bool timerClockHzVerified = false;
    bool normalCallersVerified = false;
    bool selector9d79CallerVerified = false;
};

const std::vector<R8Mbec1405BoundaryRecord> &r8Wrx90Mbec1405Boundaries();

// ---------------------------------------------------------------------------
// TRX50 Fallback Panel (tr5_mb): 12 Fields + Enable + 3 Click Paths
// ---------------------------------------------------------------------------
struct R8Tr5MbFallbackConfig {
    bool probe6c = false;
    bool probeD2 = false;
    bool probe88 = true; // true -> primary 0x88, false -> fallback 0x84
    bool probeA0 = true; // true -> secondary 0xa0, false -> fallback 0x90
    bool vrmParentTr5LlFlag = false; // VRM_PARENT[0]: 0 -> vrm1929::wr_ll, 1 -> wr_ll_tr5
    std::uint64_t fchMiscBase = UINT64_C(0xfed80e00);
    R8AmdExecMode mode = R8AmdExecMode::SafeHardwareWrite;
};

struct R8Tr5MbFirstRequest {
    std::map<std::string, std::string> edits; // 12 QLineEdit object names
    bool enableChecked = false;
};

struct R8Tr5MbFirstResult {
    int error = 0;
    int resumeError = 0;
    std::string detail;
    std::uint8_t primaryAddr = 0x88;
    std::uint8_t secondaryAddr = 0xa0;
    bool appliedModalShown = false;
    bool refreshCalled = false;
    std::uint8_t enable5cAfter = 0;
    std::uint8_t enable5dAfter = 0;
    std::vector<R8Tr5FieldEvent> fieldEvents;
};

struct R8Tr5MbSecondRequest {
    std::map<std::string, std::string> edits; // 8 QLineEdit object names (8,9,10,11,13,14,15,18)
};

struct R8Tr5MbSecondResult {
    int error = 0;
    int resumeError = 0;
    std::string detail;
    std::uint8_t v0AddrUsed = 0x88;
    std::uint8_t v1AddrUsed = 0xa0;
    bool appliedModalShown = false;
    bool refreshCalled = false;
    bool legacyLineEdit15BugTriggered = false;
    std::vector<R8Tr5FieldEvent> fieldEvents;
};

struct R8Tr5MbBclkResult {
    int error = 0;
    std::string detail;
    bool usedExternalClockGen = false; // true = probe_d2=1, false = internal FCH MMIO
    bool appliedModalShown = false;    // Always false for pushButton_7
    bool refreshCalled = false;        // Always false for pushButton_7
    bool fchProgrammed = false;
    std::uint32_t fchReg08After = 0;
    std::uint32_t fchReg10After = 0;
    std::uint32_t fchReg40After = 0;
    bool fd1Written = false;
    bool fd0Written = false;
    std::array<std::uint8_t, 8> fd1Packet{{0, 0, 0, 0, 0, 0, 0, 0}};
    std::array<std::uint8_t, 8> fd0Packet{{0, 0, 0, 0, 0, 0, 0, 0}};
    bool scratch0Written = false;
    bool scratch1Written = false;
    std::uint32_t scratch0Word = 0;
    std::uint32_t scratch1Word = 0;
    std::uint32_t strapValue = 0;
};

// Pure helper reproducing / fixing vrm1928 & vrm1929 reg 0x23 offset encoding.
std::uint16_t r8EncodeTr5AuxOffsetWord(double offsetMv, R8AmdExecMode mode);

class R8Tr5MbFallbackController {
public:
    R8Tr5MbFallbackController(R8EcTransport &ec,
                              R8SmbusI2cTransport &fchSmb,
                              R8LowLevelBus &bus,
                              const R8Tr5MbFallbackConfig &config = R8Tr5MbFallbackConfig());

    R8Tr5MbFirstResult applyFirst(const R8Tr5MbFirstRequest &request);
    R8Tr5MbSecondResult applySecond(const R8Tr5MbSecondRequest &request);
    R8Tr5MbBclkResult applyBclk(const std::string &d1_5Text,
                                const std::string &d1_6Text);

    std::uint8_t primaryAddress() const { return config_.probe88 ? 0x88u : 0x84u; }
    std::uint8_t secondaryAddress() const { return config_.probeA0 ? 0xa0u : 0x90u; }

private:
    int writeVrm192cVoltage(std::uint8_t addr, std::uint8_t page, std::uint32_t mv, int &resumeErr);
    int writeVrm192cOffset(std::uint8_t addr, std::uint8_t page, std::int32_t mv, int &resumeErr);
    int writeVrm192cWord(std::uint8_t addr, std::uint8_t page, std::uint8_t reg,
                         std::uint16_t word, int &resumeErr);
    int writeVrm1929Word(std::uint8_t page, std::uint8_t reg, std::uint16_t word, int &resumeErr);
    int writeVrm1928Word(std::uint8_t page, std::uint8_t reg, std::uint16_t word);
    int fchMiscRead32(std::uint64_t offset, std::uint32_t &out);
    int fchMiscRmw32(std::uint64_t offset, unsigned bit, std::uint32_t mask,
                     std::uint32_t fieldVal, std::uint32_t &afterOut);
    int smnRead32(std::uint32_t smnAddr, std::uint32_t &out);
    int smnWrite32(std::uint32_t smnAddr, std::uint32_t value);

    R8EcTransport &ec_;
    R8SmbusI2cTransport &fchSmb_;
    R8LowLevelBus &bus_;
    R8Tr5MbFallbackConfig config_;
};

// ---------------------------------------------------------------------------
// X870E Granite Ridge PM Raw Audit & Open-Boundary Records (r8_x870e_pm_raw)
// ---------------------------------------------------------------------------
enum class GranitePmWordClass {
    CalibratedFirmwareUnit, // 41 common words / 22 array rows (static 98.84.0 reference unit/code/ratio/count/ascii)
    TracedUncalibratedRaw,  // 19 common words (13 r7-raw + 6 known-raw) / 8 array rows
    UnlabelledRawWord       // 241 unlabelled common words
};

struct GranitePmCommonAuditEntry {
    unsigned index = 0;
    unsigned byteOffset = 0;
    std::uint32_t raw = 0;
    std::string rawHex;
    double value = 0.0;
    int error = 0; // 0 or -EDOM (NaN/Inf raw bits preserved)
    GranitePmWordClass classification = GranitePmWordClass::UnlabelledRawWord;
    std::string gapId;
    std::string gapGroup;
    std::string name;
    std::string unit;              // Always "unverified" for TracedUncalibratedRaw & UnlabelledRawWord
    bool calibrated = false;       // Always false for all raw / uncalibrated words
    bool physicalUnitVerified = false;
    bool newElfLabelPresent = false;
    bool upstreamProducerVerified = false;
    std::uint32_t smuSourceAddress = 0;
    std::string producerKind;
    std::string note;
};

struct GranitePmArraySlotValue {
    unsigned slot = 0;
    unsigned byteOffset = 0;
    std::uint32_t raw = 0;
    std::string rawHex;
    double value = 0.0;
    int error = 0; // 0 or -EDOM (NaN/Inf raw bits preserved)
};

struct GranitePmArrayRowAuditEntry {
    bool isTarget = false; // false = core row 0..17, true = target/CCD row 0..11
    unsigned row = 0;
    unsigned slotCount = 0;
    unsigned firstWordIndex = 0;
    GranitePmWordClass classification = GranitePmWordClass::TracedUncalibratedRaw;
    std::string gapId;
    std::string name;
    std::string unit;              // Always "unverified" for TracedUncalibratedRaw rows
    bool calibrated = false;       // Always false for TracedUncalibratedRaw rows
    bool physicalUnitVerified = false;
    bool newElfLabelPresent = false;
    std::uint32_t mp5SourceAddress = 0;
    std::string producerKind;
    std::string note;
#ifdef slots
#pragma push_macro("slots")
#undef slots
#define OCTOOL_RESTORE_QT_SLOTS_MACRO 1
#endif
    std::vector<GranitePmArraySlotValue> slots;
#ifdef OCTOOL_RESTORE_QT_SLOTS_MACRO
#undef OCTOOL_RESTORE_QT_SLOTS_MACRO
#pragma pop_macro("slots")
#endif
};

struct GraniteOpenBoundaryRecord {
    std::string gapId;
    std::string title;
    std::string staticEvidence;
    std::string openBoundaryReason;
    bool resolved = false;
    bool sameBootVerified = false;
    bool mp5CommitVerified = false;
    bool physicalCoreBindingVerified = false;
    bool physicalUnitVerified = false;
    bool upstreamProducerVerified = false;
    bool runtimeWriteEnabled = false;
};

struct GranitePmRawAudit {
    int error = 0;
    std::string detail;
    std::uint32_t version = 0;
    std::size_t capturedBytes = 0;
    std::size_t expectedBytes = 0;
    unsigned targetSlots = 0;
    unsigned coreSlots = 0;

    // Exact partition verification counts
    unsigned commonWordCount = 0;               // 301
    unsigned unitAnchoredCommonCount = 0;       // 41
    unsigned tracedUncalibratedCommonCount = 0; // 19 (13 r7-raw + 6 known-raw)
    unsigned r7RawCommonCount = 0;              // 13
    unsigned knownRawCommonCount = 0;           // 6
    unsigned unlabelledCommonCount = 0;         // 241
    unsigned arrayRowCount = 0;                 // 30 (18 core + 12 target)
    unsigned unitAnchoredArrayRowCount = 0;     // 22 (15 core + 7 target)
    unsigned tracedUncalibratedArrayRowCount = 0;// 8 (3 core + 5 target)
    unsigned nonFiniteWordCount = 0;

    // Non-negotiable integrity invariants (MUST always remain false)
    bool sameBootVerified = false;
    bool mp5CommitVerified = false;
    bool physicalCoreBindingVerified = false;
    bool physicalUnitVerified = false;
    bool runtimeWriteEnabled = false;
    bool hardwareAccessed = false;
    bool has620105InElf = false;
    bool has620205InElf = false;
    bool newElfGraniteLabelsAdded = false;

    std::vector<GranitePmCommonAuditEntry> commonWords;
    std::vector<GranitePmArrayRowAuditEntry> arrayRows;
    std::vector<GraniteOpenBoundaryRecord> openBoundaries;
};

const std::vector<GraniteOpenBoundaryRecord> &r8GraniteXUnknownBoundaries();

GranitePmRawAudit classifyGranitePmRawAudit(const std::vector<std::uint8_t> &bytes,
                                            std::uint32_t version,
                                            const AmdPmOptions &options = AmdPmOptions());

std::string granitePmRawAuditJson(const GranitePmRawAudit &audit);

// ---------------------------------------------------------------------------
// Modular Board Panel Registry Export (board_panel_registry.h)
// ---------------------------------------------------------------------------
PanelActionTable r8AmdGapsActions();

} }
