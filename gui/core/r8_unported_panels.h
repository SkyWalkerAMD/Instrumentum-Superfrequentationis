// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel_registry.h"
#include "r8_hw_transport.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace octool { namespace core {

// ===========================================================================
// Registry entry point for board_panel.cpp / CLI offline capture decoding.
// Signature matches board_panel.cpp `using RegistryFn = PanelActionTable (*)();`
// ===========================================================================
octool::core::PanelActionTable r8UnportedActions();

// ===========================================================================
// Body 1: arc_pm0 (ARC Monitor -- IGCL Telemetry Model)
// ===========================================================================
enum class R8ArcMemoryType {
    Hbm = 0,
    Ddr = 1,
    Ddr3 = 2,
    Ddr4 = 3,
    Ddr5 = 4,
    Lpddr = 5,
    Lpddr3 = 6,
    Lpddr4 = 7,
    Lpddr5 = 8,
    Gddr4 = 9,
    Gddr5 = 10,
    Gddr5x = 11,
    Gddr6 = 12,
    Gddr6x = 13,
    Gddr7 = 14,
    Unknown = 15
};

const char *r8ArcMemoryTypeName(R8ArcMemoryType type);

struct R8ArcAdapterInfo {
    std::uint32_t index;
    std::uint32_t deviceType; // 1 = CTL_DEVICE_TYPE_GRAPHICS
    std::string name;
    R8ArcAdapterInfo(std::uint32_t idx = 0, std::uint32_t devType = 0,
                     const std::string &n = std::string())
        : index(idx), deviceType(devType), name(n) {}
};

struct R8ArcPowerTelemetry {
    bool valid = false;
    double gpuEnergyJ = 0.0;
    double vramEnergyJ = 0.0;
    double gpuVoltageV = 0.0;
    double vramVoltageV = 0.0;
    double gpuFreqMhz = 0.0;
    double vramFreqMts = 0.0;
    std::uint32_t vramFreqUnit = 2u;     // IGCL units: 1 = "GT/s", 2 = "MT/s"
    double vramEffFreqMts = 0.0;
    std::uint32_t vramEffFreqUnit = 2u;  // IGCL units: 1 = "GT/s", 2 = "MT/s"
    double gpuTempC = 0.0;
    double vramTempC = 0.0;
    double gpuActivityPct = 0.0;
    double renderActivityPct = 0.0;
    double mediaActivityPct = 0.0;
    double fanSpeedRpm = 0.0;
    double vramReadBwGibs = 0.0;
    double vramWriteBwGibs = 0.0;
};

struct R8ArcFrequencyDomain {
    std::string handleName; // e.g. "Gpu_Hand", "Mem_Hand"
    bool available;
    double currentMhz;
    double requestedMhz;
    double tdpMhz;
    double minMhz;
    double controlMhz;      // Legacy numeric field (kept for compatibility)
    double rangeMinMhz;
    std::uint64_t throttleReasons;
    bool canControl;        // IGCL ctl_freq_properties_t::canControl ("Yes"/"No")
    double effFreqMhz;
    double maxMhz;
    std::uint64_t throttleTime;
    double voltage;
    double rangeMaxMhz;
    R8ArcFrequencyDomain(const std::string &h = std::string(), bool avail = true,
                         double cur = 0.0, double req = 0.0, double tdp = 0.0,
                         double mn = 0.0, double ctl = 0.0, double rmn = 0.0,
                         std::uint64_t thr = 0,
                         bool canCtl = false, double eff = 0.0, double mx = 0.0,
                         std::uint64_t ttime = 0, double volt = 0.0, double rmx = 0.0)
        : handleName(h), available(avail), currentMhz(cur), requestedMhz(req),
          tdpMhz(tdp), minMhz(mn), controlMhz(ctl), rangeMinMhz(rmn),
          throttleReasons(thr),
          canControl(canCtl || (ctl != 0.0)), effFreqMhz(eff), maxMhz(mx),
          throttleTime(ttime), voltage(volt), rangeMaxMhz(rmx) {}
};

struct R8ArcMemoryModule {
    std::string location; // e.g. "Device"
    bool available;
    std::uint32_t busWidthBits;
    std::uint64_t physicalBytes;
    std::uint64_t virtualBytes;
    R8ArcMemoryType type;
    R8ArcMemoryModule(const std::string &loc = std::string(), bool avail = true,
                      std::uint32_t width = 0, std::uint64_t phy = 0,
                      std::uint64_t virt = 0, R8ArcMemoryType t = R8ArcMemoryType::Unknown)
        : location(loc), available(avail), busWidthBits(width),
          physicalBytes(phy), virtualBytes(virt), type(t) {}
};

struct R8ArcEngineGroup {
    std::string name; // "Gt_Engine", "Render_Engine", "Media_Engine"
    bool available;
    double activePct;
    R8ArcEngineGroup(const std::string &n = std::string(), bool avail = true, double pct = 0.0)
        : name(n), available(avail), activePct(pct) {}
};

struct R8ArcPowerDomain {
    std::string handleName; // "PwrHandle0", ...
    bool available;
    double minPowerLimitMw;
    double pl1Mw;
    double maxPowerLimitMw;
    double pl1Tau;
    bool pl2Enabled;
    double pl2Mw;
    double pl4AcMw;
    double pl4DcMw;
    R8ArcPowerDomain(const std::string &h = std::string(), bool avail = true,
                     double minMw = 0.0, double pl1 = 0.0,
                     double maxMw = 0.0, double tau = 0.0,
                     bool pl2En = false, double pl2 = 0.0,
                     double pl4Ac = 0.0, double pl4Dc = 0.0)
        : handleName(h), available(avail), minPowerLimitMw(minMw), pl1Mw(pl1),
          maxPowerLimitMw(maxMw), pl1Tau(tau), pl2Enabled(pl2En),
          pl2Mw(pl2), pl4AcMw(pl4Ac), pl4DcMw(pl4Dc) {}
};

struct R8ArcTempSensor {
    std::string name; // "Global_TSTS", "Gpu_TSTS", "Memory_TSTS"
    bool available;
    double tempC;
    R8ArcTempSensor(const std::string &n = std::string(), bool avail = true, double c = 0.0)
        : name(n), available(avail), tempC(c) {}
};

struct R8ArcFanSensor {
    std::string name;
    bool available;
    double rpm;
    R8ArcFanSensor(const std::string &n = std::string(), bool avail = true, double r = 0.0)
        : name(n), available(avail), rpm(r) {}
};

struct R8ArcPciInfo {
    bool available = false;
    std::uint32_t domain = 0;
    int maxGen = 0;
    int maxWidth = 0;
    double maxBwGibs = 0.0;
    int currentGen = 0;
    int currentWidth = 0;
    double currentMaxBwGibs = 0.0;
};

struct R8ArcTelemetrySnapshot {
    R8ArcPowerTelemetry power;
    std::vector<R8ArcFrequencyDomain> frequencies;
    std::vector<R8ArcMemoryModule> memoryModules;
    std::vector<R8ArcEngineGroup> engines;
    std::vector<R8ArcPowerDomain> powerDomains;
    std::vector<R8ArcTempSensor> temperatures;
    std::vector<R8ArcFanSensor> fans;
    R8ArcPciInfo pci;
};

class R8IgclBackend {
public:
    virtual ~R8IgclBackend() = default;
    // Returns 0 on success; ctlResult carries the IGCL ctl_result_t code
    // (e.g. 0x40000026 for Linux CTL_RESULT_ERROR_LOAD stub).
    virtual int init(std::uint32_t &ctlResult) = 0;
    virtual int enumerateAdapters(std::vector<R8ArcAdapterInfo> &out) = 0;
    virtual int setOverclockWaiver(std::uint32_t adapterIndex) = 0;
    virtual int readTelemetrySample(std::uint32_t adapterIndex,
                                    R8ArcTelemetrySnapshot &out) = 0;
    virtual void close() = 0;
};

struct R8ArcOpenResult {
    int error = 0;
    std::uint32_t ctlResult = 0;
    bool processExitAvoided = false;
    std::string status;        // "ok", "no_device", "igcl_load_error"
    std::string dialogTitle;   // "Error" on failure
    std::string dialogMessage; // "No Device!" on failure
    std::vector<R8ArcAdapterInfo> graphicsAdapters;
};

struct R8ArcRefreshResult {
    int error = 0;
    double gpuPowerW = 0.0;
    double vramPowerW = 0.0;
    std::string formattedText;
    R8ArcTelemetrySnapshot snapshot;
};

class R8ArcMonitorController {
public:
    explicit R8ArcMonitorController(R8IgclBackend *backend);
    ~R8ArcMonitorController();

    R8ArcMonitorController(const R8ArcMonitorController &) = delete;
    R8ArcMonitorController &operator=(const R8ArcMonitorController &) = delete;

    R8ArcOpenResult open();
    R8ArcRefreshResult refresh(std::uint32_t adapterIndex, std::int64_t nowNs);
    void close();

    bool isOpen() const { return open_; }
    bool isClosed() const { return closed_; }
    double computeGpuPowerW(double energyJ, std::int64_t nowNs);
    double computeVramPowerW(double energyJ, std::int64_t nowNs);
    static std::string formatReport(const R8ArcTelemetrySnapshot &snap,
                                    double gpuPowerW, double vramPowerW);

private:
    R8IgclBackend *backend_;
    bool initSucceeded_;
    bool open_;
    bool closed_;
    bool hasPrevGpu_;
    bool hasPrevVram_;
    double prevGpuEnergyJ_;
    std::int64_t prevGpuTimeNs_;
    double prevVramEnergyJ_;
    std::int64_t prevVramTimeNs_;
    std::vector<R8ArcAdapterInfo> graphicsAdapters_;
};

// ===========================================================================
// Body 2: intel_cryo_cooler + INTEL_CRYO_COOLER (Cryo Cooler)
// ===========================================================================
enum class R8CryoCmd : std::uint8_t {
    HeartBeat = 0x00,
    GetTecTemp = 0x01,
    GetHumidity = 0x02,
    GetDewPoint = 0x03,
    GetSetpointOffset = 0x04,
    GetPCoef = 0x05,
    GetICoef = 0x06,
    GetDCoef = 0x07,
    GetPowerLevel = 0x08,
    GetHwVersion = 0x09,
    GetFwVersion = 0x0A,
    SetSetpointOffset = 0x14,
    SetPCoef = 0x15,
    SetICoef = 0x16,
    SetDCoef = 0x17,
    SetLowPowerMode = 0x18,
    SetCpuTemp = 0x19,
    SetNtcCoef = 0x1A,
    GetNtcCoef = 0x1B,
    SetTempSensorMode = 0x1C,
    SetPowerLevel = 0x1D,
    ResetBoard = 0x1E,
    GetBoardTemp = 0x1F,
    GetTecVoltage = 0x23,
    GetTecCurrent = 0x24
};

enum class R8CryoCrcMode {
    SafeUnsigned,
    LegacySignedCharQuirk
};

std::uint16_t r8CryoCrc16Ccitt(const std::uint8_t *data, std::size_t len,
                               R8CryoCrcMode mode = R8CryoCrcMode::SafeUnsigned,
                               std::uint32_t *rawAccumulatorOut = nullptr);

std::uint32_t r8CryoFloatToBits(float v);
float r8CryoBitsToFloat(std::uint32_t bits);

void r8CryoEncodeFrame(std::uint8_t cmd, std::uint32_t payload,
                       std::uint8_t tx[8],
                       R8CryoCrcMode crcMode = R8CryoCrcMode::SafeUnsigned,
                       std::uint8_t headerByte = 0xAA);

int r8CryoDecodeReply(std::uint8_t expectedCmd, const std::uint8_t rx[8],
                      std::uint32_t &payloadOut, bool verifyCrc = false,
                      R8CryoCrcMode crcMode = R8CryoCrcMode::SafeUnsigned);

double r8CryoDecodeTecVoltage(std::uint32_t payload);
double r8CryoDecodeTecCurrent(std::uint32_t payload);
std::string r8CryoFormatFwVersion(std::uint32_t payload);

const std::array<const char *, 16> &r8CryoTelemetryFieldNames();
const std::array<const char *, 18> &r8CryoHeartbeatFlagNames();
std::array<bool, 18> r8CryoDecodeHeartbeatFlags(std::uint32_t bits);

struct R8CryoSettings {
    std::uint32_t powerLevel = 0;     // 0..255
    float setpointOffset = 0.0f;      // deg C
    float pCoef = 100.0f;
    float iCoef = 1.0f;
    float dCoef = 0.0f;
    float targetCpuTemp = 20.0f;      // default "20.000" in ctor
    float thermistorCoef = 1.0f;
    std::uint32_t lowPowerMode = 0;   // 0=Disabled, 1=Enabled
    std::uint32_t tempSensorMode = 0; // 0=Digital, 1=Thermistor
};

R8CryoSettings r8CryoUnregulatedPreset();

struct R8CryoTelemetry {
    std::uint32_t hwVersion = 0;
    std::string fwVersion = "0.000";
    float tecTempC = 0.0f;
    float pcbTempC = 0.0f;
    float humidityPct = 0.0f;
    float dewPointTempC = 0.0f;
    double tecVoltageV = 0.0;
    double tecCurrentA = 0.0;
    float thermistorCoef = 0.0f;
    std::uint32_t powerLevel = 0;
    std::uint32_t lowPowerMode = 0;
    std::uint32_t tempSensorMode = 0;
    float pidPointOffset = 0.0f;
    float pCoef = 0.0f;
    float iCoef = 0.0f;
    float dCoef = 0.0f;
    std::uint32_t heartbeatBits = 0;
    std::array<bool, 18> heartbeatFlags = {{
        false, false, false, false, false, false,
        false, false, false, false, false, false,
        false, false, false, false, false, false
    }};
};

class R8CryoTransport {
public:
    virtual ~R8CryoTransport() = default;
    virtual int openDevice(const std::string &port) = 0;
    virtual int exchangeFrame(const std::uint8_t tx[8], std::uint8_t rx[8]) = 0;
    virtual void closeDevice() = 0;
};

class R8CryoCoolerController {
public:
    explicit R8CryoCoolerController(R8CryoTransport *transport,
                                    R8CryoCrcMode crcMode = R8CryoCrcMode::SafeUnsigned,
                                    bool verifyRxCrc = false);
    ~R8CryoCoolerController();

    int connect(const std::string &port);
    void disconnect();
    bool isConnected() const { return connected_; }
    bool realtimeTelemetryEnabled() const { return realtimeTelemetry_; }
    bool cryoEnabled() const { return cryoEnabled_; }
    bool unregulatedActive() const { return unregulated_; }
    R8CryoCrcMode crcMode() const { return crcMode_; }
    bool verifyRxCrc() const { return verifyRxCrc_; }

    int sendCommand(R8CryoCmd cmd, std::uint32_t txPayload, std::uint32_t &rxPayloadOut);
    int pollHeartbeat(std::uint32_t &bitsOut, std::array<bool, 18> &flagsOut);
    int pollTelemetry(R8CryoTelemetry &out);
    int setRealtimeTelemetry(bool enabled);
    int setEnableCryo(bool enabled);
    int setUnregulated(bool enabled);
    int applySettings(const R8CryoSettings &settings);
    int resetBoard();

    static int validateSettings(const R8CryoSettings &settings, std::string &detailOut);

private:
    R8CryoTransport *transport_;
    R8CryoCrcMode crcMode_;
    bool verifyRxCrc_;
    bool connected_;
    bool realtimeTelemetry_;
    bool cryoEnabled_;
    bool unregulated_;
    std::uint32_t cachedLowPowerMode_;
    std::uint32_t cachedTempSensorMode_;
};

// ===========================================================================
// Body 3: dimm_rgb + DRAM_RGB (ENE Aura DRAM RGB)
// ===========================================================================
enum class R8DramRgbMode {
    Dark = 0,
    Static = 1,
    StaticPulsate = 2,
    RunningRandom = 3
};

enum class R8DramRgbPreambleMode {
    SafeControllerAddress, // Fixes original slot-index preamble bug
    LegacySlotIndexQuirk   // Reproduces original ELF [0x00, 0x01, ...] quirk for replay
};

struct R8DramRgbLed {
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
    R8DramRgbLed(std::uint8_t r_ = 0, std::uint8_t g_ = 0, std::uint8_t b_ = 0)
        : r(r_), g(g_), b(b_) {}
};

struct R8DramRgbSlot {
    std::uint8_t slotIndex = 0;
    std::uint8_t spdAddr = 0;
    std::uint8_t rgbAddr = 0; // spdAddr | 0x40
    std::string label;        // "Dimm <hex_rgb_addr>" (Safe) or "Dimm <slot>" (Legacy)
};

struct R8DramRgbProbeResult {
    int error = 0;
    bool busFault = false;
    std::string boundary;      // "ok", "unsupported", "bus_fault"
    std::string dialogTitle;   // "Error" when unsupported
    std::string dialogMessage; // "Not Supported!" when unsupported
    std::vector<R8DramRgbSlot> dimmSlots;
};

void r8DramRgbPackLedsRbg(const std::array<R8DramRgbLed, 8> &leds,
                          std::array<std::uint8_t, 24> &out);

class R8DramRgbController {
public:
    R8DramRgbController(R8SmbusI2cTransport *bus, R8Clock *clock,
                        R8DramRgbPreambleMode preambleMode =
                            R8DramRgbPreambleMode::SafeControllerAddress);

    R8DramRgbProbeResult probeSlots();
    const std::vector<R8DramRgbSlot> &dimmSlots() const { return slots_; }
    std::vector<std::string> targetLabels() const;

    // targetIndex == -1 (or == slots_.size()) applies to all slots ("Synch").
    int applyMode(int targetIndex, R8DramRgbMode mode, R8DramRgbLed color);
    int applyDark(const R8DramRgbSlot &slot);
    int applyStatic(const R8DramRgbSlot &slot, R8DramRgbLed color);
    int applyLedArray(const R8DramRgbSlot &slot,
                      const std::array<R8DramRgbLed, 8> &leds,
                      bool continuationOnly = false);

    // Deterministic animation stepping for StaticPulsate & RunningRandom.
    bool animationActive() const { return animationActive_; }
    R8DramRgbMode activeMode() const { return activeMode_; }
    int stepAnimation();
    void stopAnimation();
    void seedPrng(std::uint32_t seed) { prngState_ = seed ? seed : 1u; }

private:
    int sendPreamble(const R8DramRgbSlot &slot);
    int clearLedRamAndEnableDirectMode(const R8DramRgbSlot &slot);
    int writeLedRamRbg(const R8DramRgbSlot &slot, const std::array<R8DramRgbLed, 8> &leds);
    std::uint8_t nextRandByte();

    R8SmbusI2cTransport *bus_;
    R8Clock *clock_;
    R8DramRgbPreambleMode preambleMode_;
    std::vector<R8DramRgbSlot> slots_;
    bool animationActive_;
    R8DramRgbMode activeMode_;
    int activeTargetIndex_;
    R8DramRgbLed baseColor_;
    int pulseStep_;
    int pulseDirection_;
    std::uint32_t prngState_;
    std::array<R8DramRgbLed, 8> runningStrip_;
};

// ===========================================================================
// Body 4: serial_mon + usb_recorder + svi_decoder (Serial Mon)
// ===========================================================================
enum class R8SerialApplyMode {
    Record = 0,
    SviDecode = 1,
    SlewRate = 2
};

constexpr std::size_t R8SerialRecordPackSize = 210000;
constexpr std::size_t R8SerialSlewPackSize = 180000;
constexpr double R8SerialSlewStepNs = 440.0;

class R8SerialTransport {
public:
    virtual ~R8SerialTransport() = default;
    virtual std::vector<std::string> enumeratePorts() = 0;
    virtual int openPort(const std::string &port, std::uint32_t txBaud,
                         std::uint32_t rxBaud) = 0;
    virtual int writeBytes(const std::uint8_t *data, std::size_t len) = 0;
    virtual int readAvailable(std::vector<std::uint8_t> &out) = 0;
    virtual int captureBound(std::size_t packSize, std::vector<std::uint8_t> &out) = 0;
    virtual void closePort() = 0;
};

struct R8SerialRecordResult {
    int error = 0;
    std::size_t sampleCount = 0;
    std::string recordCsv;
    std::string dialogTitle;
    std::string dialogMessage; // "record.csv Saved!"
};

const char *r8Svi3RegisterName(std::uint8_t regIndex);

struct R8SviDecodedPacket {
    std::string cmdType;    // "VID Cmd", "ADR_SEL", "Write Cmd", "Read Cmd", "Global Command", "Unknown Cmd"
    std::uint8_t address = 0;
    std::uint16_t vid = 0;  // Full 9-bit SVI3 VID (0..511), fixing ELF 8-bit truncation
    std::uint8_t regIndex = 0;
    std::string regName;
    std::uint8_t data = 0;
    std::uint8_t crc = 0;
    std::uint8_t endPacket = 0;
    bool slaveAck = false;
    std::string ackStatus;  // "Completed Ack", "Incomplete Ack", "Nack Invalid Cmd", "Nack Comm Error", "Ack Timeout", "TELE_TIMEOUT", or ""
    std::string summary;
};

struct R8SerialSviResult {
    int error = 0;
    std::string debugMessageTxt;
    std::string sviResultsCsv;
    std::vector<R8SviDecodedPacket> packets;
    std::string dialogTitle;
    std::string dialogMessage; // "svi_d Saved!"
};

struct R8SlewRateSample {
    double timeNs = 0.0;
    double rawCode = 0.0;
};

struct R8SerialSlewResult {
    int error = 0;
    std::string plotTitle;
    std::string xAxisLabel;
    std::string yAxisLabel;
    std::vector<R8SlewRateSample> samples;
    std::string detail;
};

R8SerialSviResult r8DecodeSviCsv(const std::string &decodeCsvContent);
// Note: ELF serial_mon::function() iterates while (idx < size - 2), excluding a 2-byte hardware
// capture trailer. Set dropTrailingWord = true for live trailer-terminated captures; default false
// preserves full-buffer decoding for offline JSON/CSV replay.
R8SerialSlewResult r8DecodeSlewRateBytes(const std::vector<std::uint8_t> &rawBytes,
                                        bool dropTrailingWord = false);

class R8SerialMonController {
public:
    explicit R8SerialMonController(R8SerialTransport *transport);
    ~R8SerialMonController();

    int initialize();
    void shutdown();

    const std::vector<std::string> &availablePorts() const { return ports_; }
    std::uint8_t activePortIndex() const { return activePortIndex_; } // 0xFF when none
    std::uint32_t txBaud() const { return txBaud_; }
    std::uint32_t rxBaud() const { return rxBaud_; }
    bool isPaused() const { return paused_; }
    const std::string &logText() const { return logText_; }

    int selectPort(int index);
    int setTxBaudText(const std::string &text);
    int setRxBaudText(const std::string &text);
    void setPaused(bool paused) { paused_ = paused; }
    void clearLog() { logText_.clear(); }
    int sendText(const std::string &text);
    int pollReceive();
    std::string buildSaveLogContent(std::string &dialogMessageOut) const;

    R8SerialRecordResult runRecord(std::size_t packSize = R8SerialRecordPackSize);
    R8SerialSviResult runSviDecode(const std::string &decodeCsvContent) const;
    R8SerialSlewResult runSlewRate(std::size_t packSize = R8SerialSlewPackSize);

private:
    int reconfigureActivePort();

    R8SerialTransport *transport_;
    std::vector<std::string> ports_;
    std::uint8_t activePortIndex_;
    std::uint32_t txBaud_;
    std::uint32_t rxBaud_;
    bool paused_;
    std::string logText_;
};

// ===========================================================================
// Body 5: whea_monitor (WHEA Monitor)
// ===========================================================================
struct R8WheaTimestamp {
    bool valid = false;
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    double second = 0.0;
    std::string dateStr;
    std::string timeStr;
};

bool r8WheaParseSystemTime(const std::string &line, R8WheaTimestamp &out);
bool r8WheaIsAfter(const R8WheaTimestamp &eventTs, const R8WheaTimestamp &bootTs);
bool r8WheaIsAfterOrEqual(const R8WheaTimestamp &eventTs, const R8WheaTimestamp &bootTs);

struct R8WheaEventRecord {
    R8WheaTimestamp timestamp;
    std::uint32_t apicId = 0;
    int threadId = -1;
    std::uint32_t pid = 0;
    std::string processName;
};

struct R8LinuxEdacDimmInfo {
    std::string id;       // e.g. "dimm0", "rank0", "csrow0"
    std::string label;    // e.g. "CPU_SrcID#0_MC#0_Chan#0_DIMM#0"
    std::string location; // e.g. "channel 0 slot 0"
    std::string memType;  // e.g. "Unbuffered-DDR5"
    std::string edacMode; // e.g. "SECDED"
    std::uint64_t sizeMb = 0;
    std::uint64_t ceCount = 0;
    std::uint64_t ueCount = 0;
};

struct R8LinuxEdacMcInfo {
    std::string id;       // e.g. "mc0"
    std::string mcName;   // e.g. "Intel_10nm Socket#0 IMC#0"
    std::uint64_t sizeMb = 0;
    std::uint64_t secondsSinceReset = 0;
    std::uint64_t ceCount = 0;
    std::uint64_t ueCount = 0;
    std::uint64_t ceNoinfoCount = 0;
    std::uint64_t ueNoinfoCount = 0;
    std::vector<R8LinuxEdacDimmInfo> dimms;
};

struct R8LinuxHwErrorEvent {
    std::string source;     // "apei_ghes", "edac", "mce"
    std::string severity;   // "corrected", "uncorrected", "fatal", "recoverable", "info", "unknown"
    std::uint64_t kmsgSeq = 0;
    std::uint64_t timestampUs = 0;
    std::uint64_t errorCount = 1;
    int cpu = -1;
    int mcId = -1;
    std::string dimmLabel;
    std::string errorType;
    std::string physAddr;
    std::string rawLine;
};

struct R8LinuxRasSummary {
    bool populated = false;
    bool kmsgAccessible = false;
    int kmsgError = 0;
    bool kmsgTruncated = false;
    std::size_t kmsgRecordsScanned = 0;
    std::uint64_t edacSysfsCeTotal = 0;
    std::uint64_t edacSysfsUeTotal = 0;
    std::uint64_t kmsgApeiCorrectedCount = 0;
    std::uint64_t kmsgApeiUncorrectedCount = 0;
    std::uint64_t kmsgEdacCeEvents = 0;
    std::uint64_t kmsgEdacCeCountSum = 0;
    std::uint64_t kmsgEdacUeEvents = 0;
    std::uint64_t kmsgEdacUeCountSum = 0;
    std::uint64_t kmsgMceEvents = 0;
    std::uint64_t totalCeErrors = 0;
    std::uint64_t totalUeErrors = 0;
    std::vector<R8LinuxEdacMcInfo> memoryControllers;
    std::vector<R8LinuxHwErrorEvent> recentEvents; // max 32, newest-first
    std::vector<std::string> dimmLabelsWithErrors;
};

struct R8LinuxKmsgParseState {
    struct PendingApeiBlock {
        std::uint64_t tag = 0;
        std::uint64_t order = 0;
        R8LinuxHwErrorEvent event;
        bool hasHeader = false;
        bool hasSeverity = false;
        bool hasDimmLocation = false;
        std::string fruText;
        std::string sectionType;
    };
    struct OrderedEvent {
        std::uint64_t order = 0;
        R8LinuxHwErrorEvent event;
    };
    std::uint64_t nextOrder = 0;
    std::vector<PendingApeiBlock> openApeiBlocks;
    std::vector<OrderedEvent> recentRing;
};

// Portable Linux /dev/kmsg and dmesg hardware-error parser (APEI/GHES, EDAC, MCE).
void r8ParseLinuxKmsgLine(const std::string &line,
                          R8LinuxRasSummary &summary,
                          R8LinuxKmsgParseState &state);
void r8FinalizeLinuxRasSummary(R8LinuxRasSummary &summary,
                               R8LinuxKmsgParseState &state);
void r8FinalizeLinuxRasSummary(R8LinuxRasSummary &summary);

struct R8WheaReport {
    int error = 0;
    bool hasBootEvent = false;
    bool linuxMceFallbackUsed = false;
    R8WheaTimestamp bootTimestamp;
    std::size_t totalRecentBootErrors = 0;
    std::size_t malformedRecordsSkipped = 0;
    std::vector<R8WheaEventRecord> recentBoot;   // max 10
    std::vector<R8WheaEventRecord> previousBoot; // max 3, deduped by timestamp
    std::string status;                          // "ok", "no_boot_event", "linux_mce_fallback"
    std::string formattedText;
    R8LinuxRasSummary linuxRas;
};

class R8WheaLogSource {
public:
    virtual ~R8WheaLogSource() = default;
    // Returns 0 on success (lines may still be empty on Linux without EVTX),
    // or negative errno on transport error.
    virtual int fetchEventXmlLines(std::vector<std::string> &linesOut) = 0;
    virtual int resolveApicToThread(std::uint32_t apicId, int &threadIdOut) = 0;
    virtual int resolvePidToName(std::uint32_t pid, std::string &nameOut) = 0;
    // Optional Linux MCE / RAS fallback lines when EVTX is unavailable.
    virtual int fetchLinuxMceFallback(std::vector<std::string> &mceLinesOut) {
        mceLinesOut.clear();
        return -ENOENT;
    }
    // Optional structured Linux EDAC sysfs + /dev/kmsg APEI/GHES/EDAC/MCE summary.
    virtual int fetchLinuxRasSummary(R8LinuxRasSummary &summaryOut) {
        summaryOut = R8LinuxRasSummary();
        return -ENOENT;
    }
};

class R8WheaMonitorController {
public:
    explicit R8WheaMonitorController(R8WheaLogSource *source);
    R8WheaReport poll();
    static R8WheaReport parseLines(const std::vector<std::string> &xmlLines,
                                   R8WheaLogSource *resolver = nullptr);

private:
    R8WheaLogSource *source_;
};

// ===========================================================================
// Body 6: Force Sensor Compatibility Summary & Dispatch
//         (Old 4-corner PressureChartWidget vs New 8-sensor NVLPressureChartWidget)
// ===========================================================================
enum class R8ForceSensorEdition {
    LegacyLinuxElf,
    LinuxElfR8,
    WindowsPe
};

enum class R8ForceSensorProtocol {
    Legacy4ZoneEcPage3,
    Nvl8ZoneEcPage2
};

struct R8ForceSensorRgb {
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
    R8ForceSensorRgb(std::uint8_t r_ = 0, std::uint8_t g_ = 0, std::uint8_t b_ = 0)
        : r(r_), g(g_), b(b_) {}
};

struct R8ForceSensorGuideLine {
    int percent;
    const char *label;
    R8ForceSensorGuideLine(int p = 0, const char *l = "") : percent(p), label(l) {}
};

struct R8ForceSensorDispatchSpec {
    R8ForceSensorEdition edition = R8ForceSensorEdition::LinuxElfR8;
    R8ForceSensorProtocol protocol = R8ForceSensorProtocol::Nvl8ZoneEcPage2;
    const char *widgetClass = "";
    const char *windowTitle = "";
    int windowWidth = 0;
    int windowHeight = 0;
    std::size_t zoneCount = 0;
    std::size_t overlayVectorSize = 0; // Always == zoneCount (fixes original OOB 4 vs 8!)
    int pollIntervalMs = 0;
    bool supportsLedMode = false;
    const char *unitSuffix = "";
    std::vector<std::string> zoneNames;
    std::array<R8ForceSensorGuideLine, 5> guideLines;
};

bool r8ForceSensorMenuVisible(R8ForceSensorEdition edition,
                              const std::string &baseboardProduct);
R8ForceSensorDispatchSpec r8ForceSensorDispatch(R8ForceSensorEdition edition);

// Exact Old-ELF EC_FORCE_SENSOR::get_gram_force_per_cm2 integer formula.
void r8ForceSensorLegacyConvert(std::uint16_t rawAdc16, int &mvOut,
                                int &percentOut, std::int64_t &gfPerCm2Out);

// Exact warmthColor RGB stop interpolation (without Qt dependency).
R8ForceSensorRgb r8ForceSensorWarmthColor(R8ForceSensorProtocol protocol, int percent);

const std::array<const char *, 4> &r8ForceSensorLegacyLedModeNames();

struct R8ForceSensorZoneSample {
    std::string name;
    int percent = 0;
    int millivolts = 0;        // Legacy 4-zone only
    std::int64_t gfPerCm2 = 0; // Legacy 4-zone only
    R8ForceSensorRgb color;
};

struct R8ForceSensorPollResult {
    int error = 0;
    R8ForceSensorProtocol protocol = R8ForceSensorProtocol::Nvl8ZoneEcPage2;
    int ledMode = -1; // 0..3 in legacy mode, -1 in NVL 8-zone mode
    std::vector<R8ForceSensorZoneSample> zones;
};

class R8ForceSensorCompatController {
public:
    R8ForceSensorCompatController(R8EcTransport *ec, R8ForceSensorEdition edition);

    const R8ForceSensorDispatchSpec &spec() const { return spec_; }
    R8ForceSensorPollResult poll();
    int readLedMode(int &modeOut);
    int writeLedMode(int mode); // Rejected with -EOPNOTSUPP on LinuxElfR8!

private:
    R8EcTransport *ec_;
    R8ForceSensorDispatchSpec spec_;
};

// ===========================================================================
// Shared EC Page 0 SMBus Mailbox Helpers (Bodies 7 & 8)
// ===========================================================================
struct R8EcSmbStats {
    unsigned launches = 0;
    unsigned polls = 0;
    bool retriedAtPoll50 = false;
};

int r8EcSmbReadByte(R8EcTransport &ec, R8Clock &clock,
                    std::uint8_t addr, std::uint8_t reg,
                    std::uint8_t &out, R8EcSmbStats *stats = nullptr);
int r8EcSmbWriteByte(R8EcTransport &ec, R8Clock &clock,
                     std::uint8_t addr, std::uint8_t reg, std::uint8_t value,
                     R8EcSmbStats *stats = nullptr);
int r8EcSmbReadWord(R8EcTransport &ec, R8Clock &clock,
                    std::uint8_t addr, std::uint8_t reg,
                    std::uint16_t &out, R8EcSmbStats *stats = nullptr);
int r8EcSmbWriteWord(R8EcTransport &ec, R8Clock &clock,
                     std::uint8_t addr, std::uint8_t reg, std::uint16_t value,
                     R8EcSmbStats *stats = nullptr);
int r8EcSmbReadBlock(R8EcTransport &ec, R8Clock &clock,
                     std::uint8_t addr, std::uint8_t reg,
                     std::uint8_t *buf, std::size_t len,
                     R8EcSmbStats *stats = nullptr);
int r8EcSmbWriteBlock(R8EcTransport &ec, R8Clock &clock,
                      std::uint8_t addr, std::uint8_t reg,
                      const std::uint8_t *buf, std::size_t len,
                      R8EcSmbStats *stats = nullptr);

// ===========================================================================
// Body 7: TRX50 am5_tuners (AM5 Tuners)
// ===========================================================================
int r8Am5TunersDecodeSignedMag(std::uint8_t raw);
std::uint8_t r8Am5TunersEncodeSignedMag(int value);

struct R8Am5TunerFieldMeta {
    const char *control;
    const char *label;
    std::uint8_t smbAddr;
    std::uint8_t smbReg;
    bool muxed;
};

struct R8Am5TunerFlagMeta {
    const char *control;
    const char *label;
    bool hiddenByDefault;
    std::uint8_t ecPage2Reg; // 0x5C or 0x5D
    std::uint8_t bitMask;
    bool inverted;           // true for Raise RComp (0x5D bit 4)
    bool hasReg59SideEffect; // true for checkBox (0x5C bit 1)
};

const std::array<R8Am5TunerFieldMeta, 11> &r8Am5TunerFieldsMeta();
const std::array<R8Am5TunerFlagMeta, 11> &r8Am5TunerFlagsMeta();

struct R8Am5TunersState {
    std::array<int, 11> values = {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};
    std::array<bool, 11> flags = {{
        false, false, false, false, false, false,
        false, false, false, false, false
    }};
    std::uint8_t rawReg5c = 0;
    std::uint8_t rawReg5d = 0;
};

struct R8Am5TunersOpResult {
    int error = 0;
    bool writeAttempted = false;
    bool muxRestored = true;
    std::string detail;
    R8Am5TunersState state;
};

class R8Am5TunersController {
public:
    R8Am5TunersController(R8EcTransport *ec, R8Clock *clock);

    R8Am5TunersOpResult refresh();
    R8Am5TunersOpResult apply(const R8Am5TunersState &desired, bool strictRange = true);

private:
    R8EcTransport *ec_;
    R8Clock *clock_;
};

// ===========================================================================
// Body 8: TRX50 am5_vrm_module + vrm192c ("TR5 VCore0 Tuners" / "TR5 VCore1 Tuners")
// ===========================================================================
struct R8Am5VrmInstanceConfig {
    std::uint8_t address = 0x80;
    std::string title = "AM5 VRM Tuners";
};

R8Am5VrmInstanceConfig r8Am5VrmVCore0Config(); // "TR5 VCore0 Tuners" @ 0x84
R8Am5VrmInstanceConfig r8Am5VrmVCore1Config(); // "TR5 VCore1 Tuners" @ 0x90

const std::array<const char *, 4> &r8Am5VrmIoutScaleItems();
const std::array<const char *, 2> &r8Am5VrmTempScaleItems();
const std::array<const char *, 16> &r8Am5VrmSlewUpItems();
const std::array<const char *, 16> &r8Am5VrmSlewDownItems();

int r8Vrm192cDecodeExponent(std::uint8_t voutMode);
int r8Vrm192cDecodeLinear16Mv(std::uint16_t raw, int exponent);
std::uint16_t r8Vrm192cEncodeLinear16Mv(int mv, int exponent);
double r8Vrm192cDecodeGamerLl(std::uint16_t raw);
std::uint16_t r8Vrm192cEncodeGamerLl(double mohms);
int r8Vrm192cDecodeFrequencyKhz(std::uint16_t raw);
std::uint16_t r8Vrm192cEncodeFrequencyKhz(int khz);

struct R8Am5VrmRailState {
    int vMinMv = 0;
    int vMaxMv = 0;
    double gamerLlMOhms = 0.0;
    int ioutScaleIdx = 0;  // 0..3
    int tempScaleIdx = 0;  // 0..1
    int slewUpIdx = 0;     // 0..15 (low nibble of sub 0x05)
    int slewDownIdx = 0;   // 0..15 (high nibble of sub 0x05)
    int frequencyKhz = 250;
};

struct R8Am5VrmState {
    std::uint8_t address = 0x80;
    std::string title;
    std::uint8_t voutModeRaw = 0;
    int voutExponent = -9;
    R8Am5VrmRailState vcore;
    R8Am5VrmRailState vsoc;
};

struct R8Am5VrmOpResult {
    int error = 0;
    int resumeError = 0;
    bool writeAttempted = false;
    bool readbackVerified = false;
    std::string detail;
    R8Am5VrmState state;
};

class R8Am5VrmController {
public:
    R8Am5VrmController(R8EcTransport *ec, R8Clock *clock,
                       const R8Am5VrmInstanceConfig &config = R8Am5VrmInstanceConfig());

    const R8Am5VrmInstanceConfig &config() const { return config_; }
    bool isCalibrated() const { return calibrated_; }
    int voutExponent() const { return voutExponent_; }

    // Calibrates VOUT_MODE at config_.address (fixing original Bug 1!).
    R8Am5VrmOpResult initialize();
    // Reads both VCore (page 0) & VSOC (page 1), reading VCore slew from
    // sub 0x05 instead of sub 0x04 (fixing original Bug 2!).
    R8Am5VrmOpResult refresh();
    // railIndex: 0 = VCore (page 0), 1 = VSOC (page 1).
    R8Am5VrmOpResult applyRail(int railIndex, const R8Am5VrmRailState &desired);

private:
    int readMfrSubBlock(std::uint8_t sub, std::uint16_t &outVal);
    int writeMfrSubBlock(std::uint8_t sub, std::uint16_t val);
    int readSingleRail(std::uint8_t page, R8Am5VrmRailState &out);

    R8EcTransport *ec_;
    R8Clock *clock_;
    R8Am5VrmInstanceConfig config_;
    bool calibrated_;
    std::uint8_t voutModeRaw_;
    int voutExponent_;
};

} }
