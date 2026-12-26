// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel.h"
#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace octool { namespace core {

// ============================================================================
// R8.4-S10: I3C Master/Slave, Wizard FSM & SpreadSheet Core (Strict C++11)
//
// Zero Qt headers, zero OS headers (portable across Linux/Windows/ASan/UBSan).
// Covers all 42 S10 classes disassembled from octool-linux/octool:
//   - 4 Non-Qt core classes: MY_UART, I3C_MASTER, I3C_SLAVE, SpreadSheetItem
//   - 38 Qt classes: SpreadSheet, SpreadSheetDelegate, 9 Wizard/Page classes,
//     3 Slave UI/Thread classes, 24 Master UI/Thread/Mode classes.
//
// Fixes all 10 verified original ELF defects (S10-B1 .. S10-B10) under default
// R84S10Mode::SafeHardwareWrite while retaining safe, bounded parity witnesses
// under R84S10Mode::FaithfulElfReplay.
// ============================================================================

enum class R84S10Mode {
    SafeHardwareWrite, // Default: applies all S10-B1..S10-B10 safety & protocol fixes
    FaithfulElfReplay  // Opt-in bounded witness reproducing original ELF quirks safely
};

using R8I3cFrame64 = std::array<std::uint8_t, 64>;

// ============================================================================
// 0. 42-Class Authoritative Inventory & Modular Registry Export
// ============================================================================

struct R84S10ClassInventoryEntry {
    const char *className;
    const char *baseClass;
    bool isQtClass;
    std::uint32_t elfSizeOf;
    const char *primaryVa;
    const char *roleSummary;
};

// Returns all 42 classes (4 non-Qt + 38 Qt) audited in R8.4-S10.
const std::vector<R84S10ClassInventoryEntry> &r84S10ClassInventory();

// Exact signature matching board_panel.cpp::findR8PanelAction:
//   using RegistryFn = PanelActionTable (*)();
// Exports 4 global actions:
//   - "r84-i3c-wizard"
//   - "r84-i3c-master-ops"
//   - "r84-i3c-slave-ops"
//   - "r84-i3c-spreadsheet"
PanelActionTable r84S10Actions();

// ============================================================================
// 1. MY_UART Portable Transport Seam & Session (Fixes S10-B10)
// ============================================================================

struct R8UsbSerialDevice {
    std::string devPath;
    std::string vendorId;  // STM32 VCP: "0483"
    std::string productId; // STM32 VCP: "5740"

    R8UsbSerialDevice() {}
    R8UsbSerialDevice(const std::string &path,
                      const std::string &vid,
                      const std::string &pid)
        : devPath(path), vendorId(vid), productId(pid) {}
};

// Pure C++11 mockable UART transport matching STM32 VCP 0483:5740 @ B1152000.
class R8I3cUartTransport {
public:
    static const char *kStm32VendorId;   // "0483"
    static const char *kStm32ProductId;  // "5740"
    static const std::uint32_t kBaudRate = 1152000u;
    static const std::uint32_t kDefaultTimeoutMs = 200u;
    static const std::size_t kFrameBytes = 64u;

    virtual ~R8I3cUartTransport() = default;
    virtual std::vector<R8UsbSerialDevice> enumerateDevices() = 0;
    virtual int openPort(const std::string &devPath,
                         std::uint32_t baudRate,
                         std::uint32_t timeoutMs) = 0;
    virtual void closePort() = 0;
    virtual bool isConnected() const = 0;
    // Returns bytes sent (>= 0) or negative -errno (e.g. -EIO, -ENODEV).
    virtual int send64(const std::uint8_t frame[64]) = 0;
    // Returns bytes read (0 on VTIME timeout, 1..maxLen on partial/full read)
    // or negative -errno (-EIO / -ENODEV on disconnect).
    virtual int receive64(std::uint8_t out[64], std::size_t maxLen) = 0;
    virtual R8Clock &clock() = 0;
};

struct R8I3cUartOpenResult {
    int error;
    std::string matchedDevPath;
    std::uint32_t configuredBaud;
    std::uint32_t configuredTimeoutMs;
    std::uint8_t vtimeDeciseconds; // (timeoutMs + 99) / 100 == 2 for 200 ms
    std::uint8_t vminBytes;        // 0
    std::string logLine;
    bool legacyUninitFdCloseRiskWitnessed;

    R8I3cUartOpenResult()
        : error(0),
          configuredBaud(0),
          configuredTimeoutMs(0),
          vtimeDeciseconds(0),
          vminBytes(0),
          legacyUninitFdCloseRiskWitnessed(false) {}
};

// RAII UART session fixing S10-B10 (initializes fd_ = -1; never closes an
// invalid/unopened descriptor on teardown; disconnects cleanly on EIO/ENODEV).
class R8I3cUartSession {
public:
    static const int kInvalidFd = -1;

    explicit R8I3cUartSession(R8I3cUartTransport &transport,
                              R84S10Mode mode = R84S10Mode::SafeHardwareWrite);
    ~R8I3cUartSession();

    R8I3cUartSession(const R8I3cUartSession &) = delete;
    R8I3cUartSession &operator=(const R8I3cUartSession &) = delete;

    R8I3cUartOpenResult openMatchingStm32(
        const std::string &vendorId = R8I3cUartTransport::kStm32VendorId,
        const std::string &productId = R8I3cUartTransport::kStm32ProductId,
        std::uint32_t baudRate = R8I3cUartTransport::kBaudRate,
        std::uint32_t timeoutMs = R8I3cUartTransport::kDefaultTimeoutMs);

    void close();

    // Wraps transport send64/receive64 with EIO/ENODEV disconnect detection.
    int sendFrame(const R8I3cFrame64 &frame);
    int receiveChunk(std::uint8_t *out, std::size_t maxLen);

    int fd() const { return fd_; }
    bool isConnected() const { return connected_ && transport_.isConnected(); }
    const std::string &devicePath() const { return devicePath_; }
    std::uint8_t vtimeDeciseconds() const { return vtime_; }
    unsigned closeCallsSuppressed() const { return closeCallsSuppressed_; }
    bool disconnectFaultObserved() const { return disconnectFaultObserved_; }
    int lastErrno() const { return lastErrno_; }
    R8I3cUartTransport &transport() { return transport_; }
    const R8I3cUartTransport &transport() const { return transport_; }
    R84S10Mode mode() const { return mode_; }

    static std::uint8_t computeVtime(std::uint32_t timeoutMs);

private:
    void handleIoError(int rc);

    R8I3cUartTransport &transport_;
    R84S10Mode mode_;
    int fd_;
    bool connected_;
    std::string devicePath_;
    std::uint8_t vtime_;
    unsigned closeCallsSuppressed_;
    bool disconnectFaultObserved_;
    int lastErrno_;
};

// ============================================================================
// 2. 64-Byte "arbi" / "arb" / "mes" Wire Codec, Reassembler & Bounded Queue
//    (Fixes S10-B1, S10-B2, S10-B6, S10-B9)
// ============================================================================

enum class R8I3cRxFrameKind {
    Unknown,
    ArbBinary, // [0..2] == "arb"
    MesAscii   // [0..2] == "mes"
};

struct R8I3cHostFrameFields {
    std::uint8_t opcode;
    std::uint8_t wrLen;
    std::uint8_t rdLen;
    std::uint8_t addrOrOffset; // addr7 << 1 for bus ops, raw offset for 0x29/0x2a
    std::uint8_t ccc;
    std::uint8_t hasDefByte;
    std::uint8_t defByte;
    std::vector<std::uint8_t> payload; // up to 53 bytes (standard chunks <= 32)

    R8I3cHostFrameFields()
        : opcode(0),
          wrLen(0),
          rdLen(0),
          addrOrOffset(0),
          ccc(0),
          hasDefByte(0),
          defByte(0) {}
};

struct R8I3cDecodedRxFrame {
    R8I3cRxFrameKind kind;
    std::uint8_t opcode;
    std::uint8_t wrLen;
    std::uint8_t rdLen;
    std::uint8_t addrOrCmd;
    std::vector<std::uint8_t> payload; // min(32, wrLen + rdLen) for ArbBinary
    std::string asciiMessage;          // bounded [4..63] (<= 60 bytes) for MesAscii
    bool legacyMesgOverflowRiskWitnessed;

    R8I3cDecodedRxFrame()
        : kind(R8I3cRxFrameKind::Unknown),
          opcode(0),
          wrLen(0),
          rdLen(0),
          addrOrCmd(0),
          legacyMesgOverflowRiskWitnessed(false) {}
};

// Builds a zero-initialized 64-byte Host->Dongle "arbi" packet.
R8I3cFrame64 encodeArbiFrame(const R8I3cHostFrameFields &fields);

// Inspects prefix [0..2] to classify "arb", "mes", or Unknown.
R8I3cRxFrameKind classifyRxFrame(const R8I3cFrame64 &frame);

// Decodes a 64-byte Dongle->Host frame safely (fixing S10-B6: bounded 60-byte
// scan for "mes" with zero malloc and zero p[64]=0 OOB write).
R8I3cDecodedRxFrame decodeRxFrame(const R8I3cFrame64 &frame);

// Partial-read reassembler fixing S10-B2 (appends incoming chunks at
// &accum_[accumLen_] instead of overwriting &accum_[0]).
class R8I3cFrameReassembler {
public:
    static const std::size_t kMaxOverflowBytes = 65536u;

    explicit R8I3cFrameReassembler(R84S10Mode mode = R84S10Mode::SafeHardwareWrite);

    void reset();
    std::size_t bufferedBytes() const { return accumLen_; }
    std::size_t overflowBytes() const { return overflow_.size(); }
    std::uint64_t overflowDroppedBytes() const { return overflowDroppedBytes_; }
    bool legacyBuf0OverwriteWitnessed() const { return legacyOverwriteWitnessed_; }

    // Feeds a chunk (1..64 bytes). Returns true and writes frameOut when a full
    // 64-byte frame completes; retains any excess bytes for the next frame.
    bool feedChunk(const std::uint8_t *data, std::size_t len, R8I3cFrame64 &frameOut);

    // Reads one chunk from session and feeds the reassembler.
    // Returns 1 if a complete frame was produced, 0 if partial/timeout, or -errno.
    int pollOnce(R8I3cUartSession &session, R8I3cFrame64 &frameOut);

private:
    R84S10Mode mode_;
    R8I3cFrame64 accum_;
    std::size_t accumLen_;
    std::deque<std::uint8_t> overflow_;
    std::uint64_t overflowDroppedBytes_;
    bool legacyOverwriteWitnessed_;
};

// Instance-owned, mutex-guarded bounded FIFO queue replacing the leaking global
// 512-slot i3c_global_store / slave_i3c_global_store pointer rings (S10-B9).
class R8I3cFrameQueue {
public:
    static const std::size_t kDefaultCapacity = 512u;

    explicit R8I3cFrameQueue(std::size_t maxCapacity = kDefaultCapacity);

    void push(const R8I3cFrame64 &frame);
    bool pop(R8I3cFrame64 &out);
    void clear();
    std::size_t size() const;
    std::size_t capacity() const { return maxCapacity_; }
    std::uint64_t totalPushed() const;
    std::uint64_t droppedOldestCount() const;

private:
    mutable std::mutex mutex_;
    std::size_t maxCapacity_;
    std::deque<R8I3cFrame64> items_;
    std::uint64_t totalPushed_;
    std::uint64_t droppedOldest_;
};

// Safe receive poller replacing ui_ibi_Working_Thread::run (fixes S10-B1
// inverted connected-branch 100% CPU spin).
struct R8I3cPollStepResult {
    int error;
    bool readAttempted;
    bool frameProduced;
    bool backedOff;
    bool legacyInvertedConnectSpinWitnessed;

    R8I3cPollStepResult()
        : error(0),
          readAttempted(false),
          frameProduced(false),
          backedOff(false),
          legacyInvertedConnectSpinWitnessed(false) {}
};

class R8I3cReceivePoller {
public:
    static const std::uint32_t kDefaultReconnectBackoffUs = 1000u;
    static const std::uint32_t kDefaultConnectedIdleYieldUs = 100u; // Matches ELF QThread::usleep(100)

    explicit R8I3cReceivePoller(
        R84S10Mode mode = R84S10Mode::SafeHardwareWrite,
        std::uint32_t reconnectBackoffUs = kDefaultReconnectBackoffUs,
        std::uint32_t connectedIdleYieldUs = kDefaultConnectedIdleYieldUs);

    void setConnectedIdleYieldUs(std::uint32_t us) { connectedIdleYieldUs_ = us; }
    std::uint32_t connectedIdleYieldUs() const { return connectedIdleYieldUs_; }

    R8I3cPollStepResult pollStep(R8I3cUartSession &session,
                                 R8I3cFrameQueue &queue);

    R8I3cFrameReassembler &reassembler() { return reassembler_; }
    const R8I3cFrameReassembler &reassembler() const { return reassembler_; }

private:
    R84S10Mode mode_;
    std::uint32_t reconnectBackoffUs_;
    std::uint32_t connectedIdleYieldUs_;
    R8I3cFrameReassembler reassembler_;
};

// ============================================================================
// 3. Error Decoder & ENTDAA Descriptor Decoder (Fixes S10-B7)
// ============================================================================

struct R8I3cErrorEntry {
    std::uint32_t codeOrMask;
    bool isLow5BitProtocolCode; // true for 0x10..0x13, 0x18..0x1e; false for single-bit >=0x20
    const char *cleanMessage;   // guaranteed NUL-terminated, no bleed
    const char *legacyElfBleed; // bounded witness of original 16-B non-NUL ELF bleed
};

// All 24 STM32 HAL_I3C error entries decoded in true_i3c_master::ibied &
// i3c_i2c_slave::ibied.
const std::vector<R8I3cErrorEntry> &r84S10ErrorTable();

struct R8I3cErrorDecodeResult {
    std::uint32_t rawMask;
    std::vector<std::string> messages;
    std::string combinedLog;
    bool legacyMultiBitFanoutWitnessed;
    bool legacyNonNulBleedWitnessed;

    R8I3cErrorDecodeResult()
        : rawMask(0),
          legacyMultiBitFanoutWitnessed(false),
          legacyNonNulBleedWitnessed(false) {}
};

// Decodes a 32-bit error word from opcode 0x1d [11..14].
// - SafeHardwareWrite: exact 5-bit protocol code match on (mask & 0x1Fu) plus
//   independent single-bit flags for bits >= 0x20, with clean NUL-terminated text.
// - FaithfulElfReplay: safely reproduces original (mask & code) multi-fire fanout
//   and bounded non-NUL bleed text (e.g. "I3C Not Allowed\rTarget Address Hex").
R8I3cErrorDecodeResult decodeI3cErrorMask(
    std::uint32_t errorMask,
    R84S10Mode mode = R84S10Mode::SafeHardwareWrite);

struct R8I3cEntdaaDescriptor {
    std::uint8_t maxDataSpeedLimit;
    std::uint8_t ibiReqCapable;
    std::uint8_t ibiPayload;
    std::uint8_t offlineCapable;
    std::uint8_t virtualTargetSupport;
    std::uint8_t advancedCapabilities;
    std::uint8_t deviceRole;
    std::uint32_t dcr;
    std::uint16_t mipiMid;
    std::uint8_t idtsel;
    std::uint16_t partId;
    std::uint8_t mipiId;
    std::string formattedLog;
    // D13-G-06: real ELF uStack_448 overwrite bug (DCR/PID overwrite offset 0, dropping BCR & DCR).
    bool legacyEntdaaBcrDcrClobberedWitnessed;
    // Deprecated compatibility alias synchronized with legacyEntdaaBcrDcrClobberedWitnessed.
    bool legacyVClamp2BleedWitnessed;

    R8I3cEntdaaDescriptor()
        : maxDataSpeedLimit(0),
          ibiReqCapable(0),
          ibiPayload(0),
          offlineCapable(0),
          virtualTargetSupport(0),
          advancedCapabilities(0),
          deviceRole(0),
          dcr(0),
          mipiMid(0),
          idtsel(0),
          partId(0),
          mipiId(0),
          legacyEntdaaBcrDcrClobberedWitnessed(false),
          legacyVClamp2BleedWitnessed(false) {}
};

// Decodes async opcode 0x1e ENTDAA slave descriptor frame [11..28].
// Fixes D13-G-06 ELF uStack_448 BCR/DCR overwrite in SafeHardwareWrite.
R8I3cEntdaaDescriptor decodeEntdaaDescriptor(
    const R8I3cFrame64 &frame,
    R84S10Mode mode = R84S10Mode::SafeHardwareWrite);

// ============================================================================
// 4. 9-Class Wizard FSM & 0x98-Byte i3c_selection_kit (Fixes S10-B8)
// ============================================================================

enum class R8I3cWizardKind {
    Full,       // i3c_select_wizard:        startId = 0 ("Configure Bus")
    MasterOnly, // i3c_select_wizard_master: startId = 1 (forces kit.isMaster = 1)
    SlaveOnly   // i3c_select_wizard_slave:  startId = 3 (forces kit.isMaster = 0)
};

enum class R8I3cWizardPageId {
    SlaveOrMaster = 0,
    MasterConfig = 1,
    MasterInit = 2,
    SlaveConfig = 3,
    SlaveImitate = 4,
    ConclusionEnd = 5,
    Finished = -1
};

enum class R8I3cLaunchTarget {
    None,
    LaunchMaster, // MainWindow::i3c_sel_done(1) with kit.isMaster != 0
    LaunchSlave   // MainWindow::i3c_sel_done(1) with kit.isMaster == 0
};

// Catalog helpers from wizard pages (22 DCRs, 13 ODRs, 4 sync units, policies).
const std::vector<std::string> &r84S10DcrCatalog();
const std::vector<std::string> &r84S10OdrCatalog();
const std::vector<std::string> &r84S10SyncTimeUnits();
const std::vector<std::string> &r84S10HotJoinPolicies();
const std::vector<std::string> &r84S10ReqMasterPolicies();
const std::vector<std::string> &r84S10IbiPolicies();

// Exact 0x98-byte (152-byte) field model of i3c_selection_kit.
struct R8I3cSelectionKit {
    static const std::size_t kRawStructBytes = 0x98u; // 152 bytes

    // Core routing & master config (+0x00 .. +0x4f)
    std::uint8_t spikeFilter;         // +0x00 (default 0x00)
    std::uint8_t isMaster;            // +0x01 (default 0x01)
    std::uint8_t cleanBusInit;        // +0x02 (default 0x01, Page 2)
    std::uint8_t staticAddrStartShl1; // +0x08 (hex "10" -> 0x20; default 0x00)
    std::uint8_t staticAddrEndShl1;   // +0x09 (hex "EF" -> 0xde; default 0x00)
    std::uint8_t policyBits;          // +0x0a: [1:0] HJ, [3:2] ReqMaster, [6:4] IBI
    std::uint8_t masterBcr;           // +0x0b & +0x30 (mirrored)
    std::uint32_t masterDcrIndex;     // +0x34 (0..21; default 0x13 = DCR_System_Controller)
    std::uint8_t masterStaticAddr;    // +0x38 (default 0xfc)
    std::uint8_t versionByte;         // +0x39: bit 5 = editorialRev, [3:0] = minorVer + 1
    std::uint16_t maxWrLen;           // +0x3a (default 0x0040 = 64)
    std::uint16_t maxRdLen;           // +0x3c (default 0x0040 = 64)
    std::uint8_t ibiLen;              // +0x3e (default 0x40 = 64)
    std::uint32_t syncTimeUnitPlus1;  // +0x40 (default 2)
    std::uint8_t syncTimeDelay;       // +0x44 (default 1)
    std::uint16_t repPeriod;          // +0x46 (default 1)
    std::uint32_t xsyncOdrPlus1;      // +0x48 (default 0x0d = 13)
    std::uint8_t allowFlags;          // +0x4c: bit 0=IBI, bit 1=ReqMaster, bit 3=HotJoin
    std::array<std::uint8_t, 3> featureEnables; // +0x4d..+0x4f (default {1, 1, 1})

    // Slave configuration block (+0x50 .. +0x87)
    std::array<std::uint8_t, 28> slaveConfigBlock; // +0x50..+0x6b
    std::uint64_t slaveDefaultCapsQword;           // +0x6c..+0x73 (default 0x0040004080400000)
    std::uint8_t slaveDefaultStaticAddr;           // +0x74 (default 0x76)
    std::uint16_t slaveTimingWord;                 // +0x7b (default 0x0238)
    std::uint32_t slaveTimingDword;                // +0x80 (default 0x0a; +0x7f is padding)

    // 48-bit Provisioned ID (+0x88 .. +0x93; [+0x90..+0x93] mirrored to [+0x88..+0x8b], +0x8e/+0x6b mirror spikeFilter)
    std::uint16_t pidMfgId;       // +0x8c [15:1] (shifted left by 1)
    bool pidRandom;               // +0x8c bit 0
    std::uint16_t pidPartId;      // +0x90 (default 0)
    std::uint8_t pidInstanceId;   // +0x92 [3:0]
    std::uint16_t pidDescriptor;  // +0x92 [15:4]

    // Page 4 Imitate (+0x94 .. +0x95)
    std::uint8_t impersonateEn;      // +0x94 (default 0x00)
    std::uint8_t impersonateDynAddr; // +0x95 (default 0x10)

    R8I3cSelectionKit();

    // Matches MainWindow::on_actionI3C_Master_Slave_triggered (0x907faa..0x90802c).
    static R8I3cSelectionKit makeMainWindowDefaults();

    // Policy bitfield accessors (+0x0a).
    void setHotJoinPolicy(std::uint8_t p);
    void setReqMasterPolicy(std::uint8_t p);
    void setIbiPolicy(std::uint8_t p);
    std::uint8_t hotJoinPolicy() const { return static_cast<std::uint8_t>(policyBits & 0x03u); }
    std::uint8_t reqMasterPolicy() const { return static_cast<std::uint8_t>((policyBits >> 2u) & 0x03u); }
    std::uint8_t ibiPolicy() const { return static_cast<std::uint8_t>((policyBits >> 4u) & 0x07u); }

    // Static address start/end helpers preserving bit 0 (+0x08, +0x09).
    void setStaticAddrRange(std::uint8_t start7, std::uint8_t end7);
    std::uint8_t staticAddrStart7() const { return static_cast<std::uint8_t>(staticAddrStartShl1 >> 1u); }
    std::uint8_t staticAddrEnd7() const { return static_cast<std::uint8_t>(staticAddrEndShl1 >> 1u); }

    // Editorial revision & minor version (+0x39).
    void setVersion(bool editorialRevGe11, std::uint8_t minorVer);
    bool editorialRevGe11() const { return (versionByte & 0x20u) != 0u; }
    std::uint8_t minorVersion() const {
        const std::uint8_t low = static_cast<std::uint8_t>(versionByte & 0x0Fu);
        return low > 0u ? static_cast<std::uint8_t>(low - 1u) : 0u;
    }

    // Slave config helpers (+0x50..+0x6b).
    void setSlaveStaticAddr(std::uint8_t addr) { slaveConfigBlock[1] = addr; }
    void setSlaveHdrDdrCap(bool en) { slaveConfigBlock[3] = en ? 1u : 0u; }
    void setSlaveBcr(std::uint8_t bcr) { slaveConfigBlock[4] = bcr; }
    void setSlaveDcr(std::uint8_t dcr) { slaveConfigBlock[5] = dcr; }
    void setSlaveIbiLen(std::uint8_t len) { slaveConfigBlock[6] = len; }
    void setSlaveSensorMandByte(std::uint8_t b) { slaveConfigBlock[7] = b; }
    void setSlaveIntOscMhz(double mhz);
    void setSlaveInaccuracyPct(double pct);
    void setSlaveMaxWrLen(std::uint16_t len);
    void setSlaveMaxRdLen(std::uint16_t len);
    void setSlaveMaxTurnaroundUs(std::uint32_t us);
    void setSlaveSpikeFilter(bool en) { slaveConfigBlock[0x1bu] = en ? 1u : 0u; }

    // Exact 0x98-byte binary representation round-trip.
    std::array<std::uint8_t, kRawStructBytes> serializeTo0x98() const;
    static R8I3cSelectionKit deserializeFrom0x98(
        const std::array<std::uint8_t, kRawStructBytes> &raw);
};

// Models MainWindow::i3c_sel_done(int res) (0x9080c0).
R8I3cLaunchTarget resolveI3cSelDone(int wizardResult, const R8I3cSelectionKit &kit);

// 9-class Wizard FSM covering i3c_select_wizard, i3c_select_wizard_master,
// i3c_select_wizard_slave, and all 6 QWizardPages (0..5).
class R8I3cWizardSession {
public:
    explicit R8I3cWizardSession(
        R8I3cWizardKind kind = R8I3cWizardKind::Full,
        const R8I3cSelectionKit &initialKit = R8I3cSelectionKit::makeMainWindowDefaults());

    R8I3cWizardKind kind() const { return kind_; }
    const char *windowTitle() const { return "Configure Bus"; }
    R8I3cWizardPageId currentPage() const { return currentPage_; }
    const std::vector<R8I3cWizardPageId> &visitedPages() const { return visitedPages_; }
    R8I3cSelectionKit &kit() { return kit_; }
    const R8I3cSelectionKit &kit() const { return kit_; }
    bool isShown() const { return shown_; }
    bool isFinished() const { return finished_; }
    int finishCode() const { return finishCode_; }
    R8I3cLaunchTarget launchTarget() const { return launchTarget_; }

    // Marks modal dialog shown and registers completion handler (fixes S10-B8).
    void show();
    void setFinishedCallback(std::function<void(int, const R8I3cSelectionKit &)> cb);

    // Page 0 choice helper (Master -> nextId 1, Slave -> nextId 3).
    void chooseRole(bool asMaster);

    // Computes QWizardPage::nextId() verbatim from ELF page transition graph.
    R8I3cWizardPageId nextPageId() const;

    // Advances to nextPageId(); completes with result=1 when on ConclusionEnd (5).
    R8I3cWizardPageId advance();

    // Cancels the wizard (result=0 -> i3c_sel_done(0) returns LaunchTarget::None).
    void cancel();

private:
    R8I3cWizardKind kind_;
    R8I3cSelectionKit kit_;
    R8I3cWizardPageId currentPage_;
    std::vector<R8I3cWizardPageId> visitedPages_;
    bool shown_;
    bool finished_;
    int finishCode_;
    R8I3cLaunchTarget launchTarget_;
    std::function<void(int, const R8I3cSelectionKit &)> onFinished_;
};

// ============================================================================
// 5. SpreadSheet / SpreadSheetItem / SpreadSheetDelegate Core
// ============================================================================

enum class R8I3cGridViewMode {
    Byte = 0,  // colW = 2: 4x16 (64 B) or 16x16 (256 B)
    Word = 1,  // colW = 4: 4x8  (64 B) or 16x8  (256 B), little-endian u16
    Dword = 2  // colW = 8: 4x4  (64 B) or 16x4  (256 B), little-endian u32
};

// Exact SpreadSheetItem::data(int role) (0x1688664) role metadata.
struct R8I3cSpreadSheetItemData {
    bool valid;
    std::string text;      // Roles 0 (Display), 2 (Edit), 4 (StatusTip)
    int alignmentFlags;    // Role 7: 0x82 (Qt::AlignRight | Qt::AlignVCenter)
    int foregroundColorId; // Role 9: 9 (Qt::blue)

    R8I3cSpreadSheetItemData()
        : valid(false), alignmentFlags(0), foregroundColorId(0) {}
};

// Reusable uppercase-hex register grid (NO formula engine).
class R8I3cRegisterGrid {
public:
    static const int kAlignRightVCenter = 0x82; // Qt::AlignRight | Qt::AlignVCenter
    static const int kQtBlueColorId = 9;        // Qt::blue
    static const std::size_t kMaxBufferBytes = 1048576u; // 1 MiB cap preventing SIZE_MAX round-up wrap

    R8I3cRegisterGrid(std::size_t bufferBytes = 64u,
                      R8I3cGridViewMode viewMode = R8I3cGridViewMode::Byte,
                      const std::string &title = "Wr Payload");

    const std::string &title() const { return title_; }
    void setTitle(const std::string &t) { title_ = t; }
    std::size_t bufferBytes() const { return bufferBytes_; }
    R8I3cGridViewMode viewMode() const { return viewMode_; }
    std::size_t rows() const { return rows_; }
    std::size_t cols() const { return cols_; }
    std::size_t colWidthChars() const { return colW_; }
    int columnPixelWidth(int fontHeight) const {
        if (fontHeight <= 0) return 5;
        const std::int64_t width =
            static_cast<std::int64_t>(colW_) * static_cast<std::int64_t>(fontHeight) + 5;
        if (width > static_cast<std::int64_t>(std::numeric_limits<int>::max())) {
            return std::numeric_limits<int>::max();
        }
        return static_cast<int>(width);
    }

    // Uppercase hex headers "0".."F".
    std::vector<std::string> rowHeaders() const;
    std::vector<std::string> colHeaders() const;

    // Switch Byte/Word/Dword preserving underlying raw bytes seamlessly.
    int setViewMode(R8I3cGridViewMode newMode);

    // Cell accessors (uppercase hex string, initialized to "0").
    std::string cellText(std::size_t row, std::size_t col) const;
    int setCellText(std::size_t row, std::size_t col, const std::string &hexText);

    // Models SpreadSheetItem::data(int role).
    R8I3cSpreadSheetItemData itemData(std::size_t row, std::size_t col, int role) const;

    // Models SpreadSheetDelegate column completer (skips row 0 verbatim).
    std::vector<std::string> delegateColumnCompletions(std::size_t col) const;

    // Lossless little-endian packing/unpacking between raw bytes & grid cells.
    int loadBytes(const std::uint8_t *data, std::size_t len);
    std::vector<std::uint8_t> dumpBytes() const;

private:
    void reconfigureDimensions();
    void unpackBufferToCells();
    int packCellToBuffer(std::size_t row, std::size_t col, std::uint32_t value);
    static std::string formatCellHex(std::uint32_t value);

    std::string title_;
    std::size_t bufferBytes_;
    R8I3cGridViewMode viewMode_;
    std::size_t rows_;
    std::size_t cols_;
    std::size_t colW_;
    std::vector<std::uint8_t> raw_;
    std::vector<std::string> cells_;
};

// ============================================================================
// 6. I3C_MASTER Protocol Engine (20 Modes, 57 CCCs, 33 DefBytes, 34-Step Init)
//    (Fixes S10-B1, S10-B3, S10-B4, S10-B6, S10-B7, S10-B8, S10-B9)
// ============================================================================

enum class R8I3cMasterUiMode {
    I3cCccNone = 0,
    I3cCccReset = 1,
    I3cCccSetAasa = 2,
    I3cCccBroadcast = 3,
    I3cCccDirect = 4,
    I3cResetAndInit = 5,
    I3cCccEntdaa = 6,
    I3cCccDirectJustAddr = 7,
    I3cCccHdrDdr = 8,
    I3cCccDefiningByteBroadcast = 9,
    I3cCccDefiningByteDirect = 10,
    I3cResetNumStaticSlaves = 11,
    I3cBroadcastHeader = 12,
    I3cByte = 13,
    I3cWord = 14,
    I3cBlock = 15,
    I2cByte = 16,
    I2cWord = 17,
    I2cBlock = 18,
    RoleHandover = 19
};

struct R8I3cCccDescriptor {
    const char *label;
    std::uint8_t code;
    bool isDirect;
    std::uint8_t autoWrLen; // verified from ccc_container_activated (0x9f80a0 / 0x16894f0)
    std::uint8_t autoRdLen;
};

struct R8I3cDefiningByteDescriptor {
    const char *label;
    std::uint8_t value;
};

const std::vector<std::string> &r84S10MasterModeNames();          // 20 modes
const std::vector<R8I3cCccDescriptor> &r84S10CccCatalog();        // 57 CCCs (28 Bcast + 29 Direct)
const std::vector<R8I3cDefiningByteDescriptor> &r84S10DefBytes(); // 33 DefBytes
const std::vector<std::string> &r84S10BusInitStepNames();         // 34 exact Bus Init steps

struct R8I3cMasterBusCharacteristics {
    std::uint16_t maxWrLen;       // payload[2] / rx[13] (I3C_MASTER+0x3d2)
    std::uint16_t maxRdLen;       // payload[3] / rx[14] (I3C_MASTER+0x3d4)
    std::uint8_t staticAddrStart; // 7-bit; wire payload[4] / rx[15] is shifted << 1
    std::uint8_t staticAddrEnd;   // 7-bit; wire payload[5] / rx[16] is shifted << 1
    std::uint8_t hjPolicy;
    std::uint8_t reqMasterPolicy;
    std::uint8_t ibiPolicy;
    std::uint8_t bcr;
    std::uint32_t dcr;

    R8I3cMasterBusCharacteristics()
        : maxWrLen(0),
          maxRdLen(0),
          staticAddrStart(0),
          staticAddrEnd(0),
          hjPolicy(0),
          reqMasterPolicy(0),
          ibiPolicy(0),
          bcr(0),
          dcr(0) {}
};

struct R8I3cMasterStatus {
    bool ack;                       // rx[11] bit 0 (I3C_MASTER+0x3e4)
    bool slaveStopPrematurely;      // rx[11] bit 1 (I3C_MASTER+0x3e7)
    bool parError;                  // rx[11] bit 2 (I3C_MASTER+0x3e6)
    bool crcError;                  // rx[11] bit 3 (I3C_MASTER+0x3e5)
    std::uint16_t readBytes;        // rx[12..13] LE u16 (I3C_MASTER+0x3e8)
    std::uint8_t interruptBytes;    // rx[15] (I3C_MASTER+0x3ea)
    std::uint8_t staticSlaveCount;  // rx[16] clamped <= 16 (I3C_MASTER+0x3ed)
    std::uint8_t dynamicSlaveCount; // rx[17] clamped <= 16 (I3C_MASTER+0x3eb)
    std::vector<std::uint8_t> dynamicAddresses; // default 0x10, 0x12, ...

    R8I3cMasterStatus()
        : ack(false),
          slaveStopPrematurely(false),
          parError(false),
          crcError(false),
          readBytes(0),
          interruptBytes(0),
          staticSlaveCount(0),
          dynamicSlaveCount(0) {}
};

struct R8I3cTransactionRequest {
    std::uint32_t startTxMode; // I3C_MASTER::start_transaction jump-table mode (0..11)
    bool isI2c;
    std::uint8_t addr7;
    std::uint8_t wrLen;
    std::uint8_t rdLen;
    std::vector<std::uint8_t> wrPayload;

    R8I3cTransactionRequest()
        : startTxMode(0), isI2c(false), addr7(0), wrLen(0), rdLen(0) {}
};

struct R8I3cTransactionResult {
    int error;
    bool frameSent;
    std::uint8_t sentOpcode;
    R8I3cFrame64 txFrame;
    bool legacyHdrDdrNoOpWitnessed;
    bool legacyHdrDdrOffByOneWitnessed;

    R8I3cTransactionResult()
        : error(0),
          frameSent(false),
          sentOpcode(0),
          legacyHdrDdrNoOpWitnessed(false),
          legacyHdrDdrOffByOneWitnessed(false) {
        txFrame.fill(0);
    }
};

struct R8I3cBusInitResult {
    int error;
    unsigned stepsCompleted;
    std::vector<std::string> executedSteps;

    R8I3cBusInitResult() : error(0), stepsCompleted(0) {}
};

struct R8I3cMasterEventSummary {
    std::vector<std::string> logLines;
    std::vector<R8I3cEntdaaDescriptor> entdaaSlaves;
    std::vector<R8I3cErrorDecodeResult> errors;
    bool rebuildSlaveTabsRequested;
    bool roleSwitchToSlaveRequested;
    bool busCharUpdated;
    std::uint8_t handoverTargetAddr;
    std::vector<std::uint8_t> lastIbiPayload;
    std::uint8_t lastIbiAddr;
    std::vector<std::uint8_t> lastRdBytes;

    R8I3cMasterEventSummary()
        : rebuildSlaveTabsRequested(false),
          roleSwitchToSlaveRequested(false),
          busCharUpdated(false),
          handoverTargetAddr(0),
          lastIbiAddr(0) {}
};

class R8I3cMasterController {
public:
    static const std::uint32_t kMonitorIntervalMs = 500u;
    static const unsigned kHjRoleIbiTickPeriod = 7u;
    static const std::uint64_t kDefaultMaxAckWaitUs = 2000000u;
    static const std::uint32_t kDefaultAckPollDelayUs = 1000u;

    // Master opcodes (0x01..0x24, 0x31/0x32)
    static const std::uint8_t kOpDefByteRead = 0x01u;
    static const std::uint8_t kOpDefByteWrite = 0x02u;
    static const std::uint8_t kOpDirectCccRead = 0x03u;
    static const std::uint8_t kOpDirectCccWrite = 0x04u;
    static const std::uint8_t kOpHdrDdrRead = 0x05u;  // Clean-room fix for S10-B4
    static const std::uint8_t kOpHdrDdrWrite = 0x06u; // Clean-room fix for S10-B4
    static const std::uint8_t kOpBroadcastCccWrite = 0x08u;
    static const std::uint8_t kOpI3cSdrRead = 0x09u;
    static const std::uint8_t kOpI3cSdrWrite = 0x0au;
    static const std::uint8_t kOpI3cPrivateRead = 0x0bu;
    static const std::uint8_t kOpI3cPrivateWrite = 0x0cu;
    static const std::uint8_t kOpI2cRepStartRead = 0x0du;
    static const std::uint8_t kOpI2cRepStartWrite = 0x0eu;
    static const std::uint8_t kOpI2cRead = 0x0fu;
    static const std::uint8_t kOpI2cWrite = 0x10u;
    static const std::uint8_t kOpIbiEnable = 0x11u;
    static const std::uint8_t kOpIbiDisable = 0x12u;
    static const std::uint8_t kOpHotJoinEnable = 0x13u;
    static const std::uint8_t kOpHotJoinDisable = 0x14u;
    static const std::uint8_t kOpReqMasterEnable = 0x15u;
    static const std::uint8_t kOpReqMasterDisable = 0x16u;
    static const std::uint8_t kOpRstdaa = 0x17u;
    static const std::uint8_t kOpEntdaa = 0x18u;
    static const std::uint8_t kOpSetAasa = 0x19u;
    static const std::uint8_t kOpI3cScan = 0x1bu;
    static const std::uint8_t kOpStaticScan = 0x1cu;
    static const std::uint8_t kOpAsyncError = 0x1du;
    static const std::uint8_t kOpAsyncEntdaaDesc = 0x1eu;
    static const std::uint8_t kOpUpdateBus = 0x1fu;
    static const std::uint8_t kOpGetBusChar = 0x20u;
    static const std::uint8_t kOpUpdateStatus = 0x21u;
    static const std::uint8_t kOpResetStaticCount = 0x22u;
    static const std::uint8_t kOpRoleHandover = 0x23u;
    static const std::uint8_t kOpConfigureMaster = 0x24u;
    static const std::uint8_t kOpForceEnable = 0x31u;
    static const std::uint8_t kOpForceDisable = 0x32u;

    explicit R8I3cMasterController(
        R8I3cUartSession &session,
        const R8I3cSelectionKit &kit = R8I3cSelectionKit::makeMainWindowDefaults(),
        R84S10Mode mode = R84S10Mode::SafeHardwareWrite);

    void setAckWaitBudget(std::uint64_t maxWaitUs, std::uint32_t pollDelayUs = kDefaultAckPollDelayUs);
    R84S10Mode mode() const { return mode_; }
    const R8I3cSelectionKit &kit() const { return kit_; }
    const R8I3cMasterBusCharacteristics &busCharacteristics() const { return busChar_; }
    const R8I3cMasterStatus &status() const { return status_; }
    const std::vector<std::uint8_t> &staticSlaveAddresses() const { return staticAddrs_; }
    R8I3cRegisterGrid &wrGrid() { return wrGrid_; }
    R8I3cRegisterGrid &rdGrid() { return rdGrid_; }
    const R8I3cRegisterGrid &wrGrid() const { return wrGrid_; }
    const R8I3cRegisterGrid &rdGrid() const { return rdGrid_; }
    R8I3cFrameQueue &rxQueue() { return rxQueue_; }
    unsigned monitorTickCount() const { return monitorTickCount_; }
    unsigned hjRoleIbiUpdateCount() const { return hjRoleIbiUpdateCount_; }

    void setEventFlags(bool hjAllowed, bool reqMasterAllowed, bool ibiAllowed);
    void setDynamicSlaveAddresses(const std::vector<std::uint8_t> &addrs);
    void setSlaveDescriptors(const std::vector<std::uint8_t> &bcrs,
                             const std::vector<std::uint8_t> &dcrs);

    // MIPI I3C odd-parity 7-bit address byte for GETACCMST (0x91):
    // (addr7 << 1) | ((popcount(addr7) & 1) ^ 1).
    static std::uint8_t encodeOddParityAddr7(std::uint8_t addr7);

    // Core Master protocol operations (all waits bounded via R8Clock - S10-B3).
    int configureComport();
    int initialize();
    int updateBus();
    int getBusChar(R8I3cMasterBusCharacteristics *out = nullptr);
    int updateStatus(R8I3cMasterStatus *out = nullptr);
    int getAccmst(std::uint8_t addr8, bool &acceptedOut, std::uint8_t *rawRespOut = nullptr);
    int resetNumStaticSlaves();
    int cccReset();
    int setAasa();
    int busInit0();
    int busInit1(std::vector<std::uint8_t> *foundOut = nullptr);
    int busInit2(std::uint8_t *dynCountOut = nullptr);
    int staticAddressUpdate(std::vector<std::uint8_t> *foundOut = nullptr);
    int i3cScan(std::vector<std::uint8_t> &foundOut);
    int forceMode(bool enable);
    int updateHjRoleIbi();

    // Direct/Broadcast transaction dispatcher (start_transaction jump table 0..11).
    R8I3cTransactionResult startTransaction(const R8I3cTransactionRequest &req);

    // HDR-DDR write/read (fixes S10-B4 in SafeHardwareWrite).
    R8I3cTransactionResult hdrDdrWrite(std::uint8_t addr8,
                                       std::uint8_t cmd,
                                       const std::vector<std::uint16_t> &words);
    R8I3cTransactionResult hdrDdrRead(std::uint8_t addr8,
                                      std::uint8_t cmd,
                                      std::size_t wordCount,
                                      std::vector<std::uint16_t> &wordsOut);

    // SMBus / I2C / I3C helper operations (modes 13..18).
    int i2cSmbWriteByte(std::uint8_t addr8, std::uint8_t cmd, std::uint8_t val);
    int i2cSmbReadByte(std::uint8_t addr8, std::uint8_t cmd, std::uint8_t &out);
    int i2cSmbWriteWord(std::uint8_t addr8, std::uint8_t cmd, std::uint16_t val);
    int i2cSmbReadWord(std::uint8_t addr8, std::uint8_t cmd, std::uint16_t &out);
    int i2cSmbWriteBlock(std::uint8_t addr8, std::uint8_t cmd, const std::vector<std::uint8_t> &data);
    int i2cSmbReadBlock(std::uint8_t addr8, std::uint8_t cmd, std::size_t len, std::vector<std::uint8_t> &out);

    int i3cSmbWriteByte(std::uint8_t addr8, std::uint8_t cmd, std::uint8_t val);
    int i3cSmbReadByte(std::uint8_t addr8, std::uint8_t cmd, std::uint8_t &out);
    int i3cSmbWriteWord(std::uint8_t addr8, std::uint8_t cmd, std::uint16_t val);
    int i3cSmbReadWord(std::uint8_t addr8, std::uint8_t cmd, std::uint16_t &out);
    int i3cSmbWriteBlock(std::uint8_t addr8, std::uint8_t cmd, const std::vector<std::uint8_t> &data);
    int i3cSmbReadBlock(std::uint8_t addr8, std::uint8_t cmd, std::size_t len, std::vector<std::uint8_t> &out);

    // Full 34-step Bus Init matching bus_init::init_clicked (0x59d940).
    R8I3cBusInitResult performBusInit34();

    // 500 ms monitor tick (drains pending RX + triggers updateHjRoleIbi every 7th tick).
    R8I3cMasterEventSummary monitorTick();

    // Drains rxQueue_ and dispatches "arb" / "mes" frames (0x11, 0x13, 0x18, 0x1b, 0x1d, 0x1e, 0x23).
    R8I3cMasterEventSummary clearPending();

    // Fixes S10-B8: RAII SlaveOnly wizard created, connected, shown, and routed cleanly.
    R8I3cWizardSession *requestRoleRelinquish(
        std::function<void(const R8I3cSelectionKit &)> onSwitchToSlave);
    const R8I3cWizardSession *activeRelinquishWizard() const { return relinquishWizard_.get(); }
    void dismissRelinquishWizard() { relinquishWizard_.reset(); }

private:
    int waitForAckOpcode(std::uint8_t expectedOpcode, R8I3cFrame64 &ackFrameOut);
    int sendSimpleOpcode(std::uint8_t opcode);
    int sendDirectCcc(std::uint8_t addr7, std::uint8_t ccc, std::uint8_t rdLen,
                      const std::vector<std::uint8_t> &extraWr = std::vector<std::uint8_t>());
    int sendBroadcastCcc(std::uint8_t ccc,
                         const std::vector<std::uint8_t> &extraWr = std::vector<std::uint8_t>());
    int sendDefByteCcc(std::uint8_t addr7, std::uint8_t ccc, std::uint8_t defByte,
                       std::uint8_t rdLen,
                       const std::vector<std::uint8_t> &extraWr = std::vector<std::uint8_t>());
    void processSingleRxFrame(const R8I3cFrame64 &frame, R8I3cMasterEventSummary &summary);

    R8I3cUartSession &session_;
    R8I3cSelectionKit kit_;
    R84S10Mode mode_;
    std::uint64_t maxAckWaitUs_;
    std::uint32_t ackPollDelayUs_;
    R8I3cReceivePoller poller_;
    R8I3cFrameQueue rxQueue_;
    R8I3cMasterBusCharacteristics busChar_;
    R8I3cMasterStatus status_;
    std::vector<std::uint8_t> staticAddrs_;
    std::vector<std::uint8_t> slaveBcrs_;
    std::vector<std::uint8_t> slaveDcrs_;
    R8I3cRegisterGrid wrGrid_;
    R8I3cRegisterGrid rdGrid_;
    bool hjAllowed_;
    bool reqMasterAllowed_;
    bool ibiAllowed_;
    unsigned monitorTickCount_;
    unsigned hjRoleIbiUpdateCount_;
    std::unique_ptr<R8I3cWizardSession> relinquishWizard_;
};

// ============================================================================
// 7. I3C_SLAVE Protocol Engine (0x23, 0x26, 0x28..0x2b, 0x2d & Events)
//    (Fixes S10-B2, S10-B3, S10-B5, S10-B6, S10-B7, S10-B9)
// ============================================================================

// Exact 21 live status fields unpacked by I3C_SLAVE::update_slave_status (0x3b42d0)
// plus initialOffset (+0x4f) shown in i3c_i2c_slave_activity::refresh (0x58c070).
struct R8I3cSlaveStatus {
    std::uint8_t currentOffset;         // +0x4e (w0[23:16])
    std::uint8_t newAssignedAddress;    // +0x4c (w0[31:24])
    bool ddrCrcError;                   // +0x30 (b1 bit 4)
    bool ddrFatalError;                 // +0x31 (b1 bit 3)
    bool ddrParError;                   // +0x32 (b1 bit 2)
    bool addressAssigned;               // +0x33 (b0 bit 7)
    bool i3cMode;                       // +0x34 (b0 bit 6)
    bool parError;                      // +0x35 (b1 bit 1)
    bool slaveInRead;                   // +0x51 (b0 bit 1)
    bool slaveReadDone;                 // +0x52 (b0 bit 2)
    bool roleChanged;                   // +0x36 (b0 bit 4)
    bool slaveTBitError;                // +0x37 (b1 bit 0)
    bool slaveInWrite;                  // +0x50 (b0 bit 0)
    bool slaveWriteReady;               // +0x53 (b0 bit 3)
    std::uint16_t bytesSent;            // +0x40 (w1[15:0])
    std::uint16_t bytesWrittenTo;       // +0x42 (w1[31:16])
    std::uint8_t currentOutputDataRate; // +0x44 (w2[15:8])
    std::uint16_t maxWrLenOut;          // +0x46 (w2[31:16])
    std::uint8_t totalSlaves;           // +0x4a (w2[7:0])
    std::uint8_t ibiLenOut;             // +0x4b (w3[23:16])
    std::uint16_t maxRdLenOut;          // +0x48 (w3[15:0])
    std::uint8_t initialOffset;         // +0x4f

    R8I3cSlaveStatus()
        : currentOffset(0),
          newAssignedAddress(0),
          ddrCrcError(false),
          ddrFatalError(false),
          ddrParError(false),
          addressAssigned(false),
          i3cMode(false),
          parError(false),
          slaveInRead(false),
          slaveReadDone(false),
          roleChanged(false),
          slaveTBitError(false),
          slaveInWrite(false),
          slaveWriteReady(false),
          bytesSent(0),
          bytesWrittenTo(0),
          currentOutputDataRate(0),
          maxWrLenOut(0),
          totalSlaves(0),
          ibiLenOut(0),
          maxRdLenOut(0),
          initialOffset(0) {}
};

struct R8I3cSlaveTxResult {
    int error;
    R8I3cFrame64 txFrame;
    bool legacyTxPayloadMisdirectedWitnessed;

    R8I3cSlaveTxResult() : error(0), legacyTxPayloadMisdirectedWitnessed(false) {
        txFrame.fill(0);
    }
};

struct R8I3cSlaveEventSummary {
    std::vector<std::string> logLines;
    std::vector<R8I3cErrorDecodeResult> errors;
    bool hotJoinAcked;
    std::uint8_t dynamicAddress;
    bool switchToMasterRequested;
    bool refreshRxRequested;
    std::uint8_t lastCommand;
    std::uint8_t lastReceivedBytes;
    std::uint8_t lastTransmittedBytes;

    R8I3cSlaveEventSummary()
        : hotJoinAcked(false),
          dynamicAddress(0),
          switchToMasterRequested(false),
          refreshRxRequested(false),
          lastCommand(0),
          lastReceivedBytes(0),
          lastTransmittedBytes(0) {}
};

class R8I3cSlaveController {
public:
    static const std::uint8_t kOpConfigureSlave = 0x23u;
    static const std::uint8_t kOpWriteConfig = 0x26u;
    static const std::uint8_t kOpUpdateStatus = 0x28u;
    static const std::uint8_t kOpSetTxBuffer = 0x29u;
    static const std::uint8_t kOpGetRxBuffer = 0x2au;
    static const std::uint8_t kOpHotJoin = 0x2bu;
    static const std::uint8_t kOpRequestMastership = 0x2du;
    static const std::uint8_t kOpEventCommand = 0x2eu;
    static const std::uint8_t kOpEventReceived = 0x2fu;
    static const std::uint8_t kOpEventTransmitted = 0x30u;
    static const std::uint8_t kOpAsyncError = 0x1du;

    explicit R8I3cSlaveController(
        R8I3cUartSession &session,
        const R8I3cSelectionKit &kit = R8I3cSelectionKit::makeMainWindowDefaults(),
        R84S10Mode mode = R84S10Mode::SafeHardwareWrite);

    void setAckWaitBudget(std::uint64_t maxWaitUs,
                          std::uint32_t pollDelayUs = R8I3cMasterController::kDefaultAckPollDelayUs);
    R84S10Mode mode() const { return mode_; }
    const R8I3cSlaveStatus &status() const { return status_; }
    const std::array<std::uint8_t, 32> &configBlock() const { return configBlock_; }
    R8I3cRegisterGrid &txGrid() { return txGrid_; }
    R8I3cRegisterGrid &rxGrid() { return rxGrid_; }
    const R8I3cRegisterGrid &txGrid() const { return txGrid_; }
    const R8I3cRegisterGrid &rxGrid() const { return rxGrid_; }
    R8I3cFrameQueue &rxQueue() { return rxQueue_; }

    int configureComport();
    int initialize();
    int updateConfig(const std::array<std::uint8_t, 32> &cfg);
    int updateSlaveStatus(R8I3cSlaveStatus *out = nullptr);

    // Fixes S10-B5: copies caller payload directly into frame[11..11+len-1].
    R8I3cSlaveTxResult setTxBuffer(std::uint8_t offset,
                                   const std::uint8_t *data,
                                   std::size_t len);
    int writeFullTxBuffer256(const std::array<std::uint8_t, 256> &buf);

    int getRxBuffer(std::uint8_t offset, std::size_t len, std::uint8_t *out);
    int readFullRxBuffer256(std::array<std::uint8_t, 256> &out);

    int doHotJoin(bool enable);
    int requestMastership();

    // Polls UART chunks (using partial-read-safe S10-B2 reassembler) and
    // dispatches events 0x1d, 0x2b, 0x2d, 0x2e, 0x2f, 0x30 + "mes" logs.
    R8I3cPollStepResult pollReceiveStep();
    R8I3cSlaveEventSummary processPendingEvents();

    // Launches RAII MasterOnly wizard (1 -> 2 -> 5) upon 0x2d Switch-to-Master.
    R8I3cWizardSession *beginSwitchToMasterWizard(
        std::function<void(const R8I3cSelectionKit &)> onSwitchToMaster);
    const R8I3cWizardSession *activeMasterWizard() const { return masterWizard_.get(); }

    // Pure status unpack helper for direct unit & capture verification.
    static R8I3cSlaveStatus unpackStatusPayload(const std::uint8_t payload16[16],
                                                std::uint8_t initialOffset = 0);

private:
    int waitForAckOpcode(std::uint8_t expectedOpcode, R8I3cFrame64 &ackFrameOut);
    void dispatchSingleFrame(const R8I3cFrame64 &frame, R8I3cSlaveEventSummary &summary);

    R8I3cUartSession &session_;
    R8I3cSelectionKit kit_;
    R84S10Mode mode_;
    std::uint64_t maxAckWaitUs_;
    std::uint32_t ackPollDelayUs_;
    R8I3cReceivePoller poller_;
    R8I3cFrameQueue rxQueue_;
    std::array<std::uint8_t, 32> configBlock_;
    std::array<std::uint8_t, 256> shadowTx_;
    std::array<std::uint8_t, 256> shadowRx_;
    R8I3cSlaveStatus status_;
    R8I3cRegisterGrid txGrid_;
    R8I3cRegisterGrid rxGrid_;
    std::unique_ptr<R8I3cWizardSession> masterWizard_;
};

} } // namespace octool::core
