// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_panel_registry.h"
#include "r7_global_route.h"
#include "r8_hw_transport.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace octool { namespace core {

// ---------------------------------------------------------------------------
// 1. Platform & Detection Helpers (R8.1 startup probes)
// ---------------------------------------------------------------------------
struct PciIdEntry {
    std::uint16_t vendor;
    std::uint16_t device;
    PciIdEntry(std::uint16_t v = 0, std::uint16_t d = 0) : vendor(v), device(d) {}
};

struct StrixHaloDetectResult {
    bool isGpt;
    bool isStrixHalo;
    unsigned setToGptCalls; // 2 when PCI 1022:1507 present on AMD (matches original double-init quirk)
    StrixHaloDetectResult(bool gpt = false, bool strix = false, unsigned calls = 0)
        : isGpt(gpt), isStrixHalo(strix), setToGptCalls(calls) {}
};

// Mirrors MainWindow AMD startup sequence: is_gpt() (0x228b80) + is_strix_halo() (0x228bf0).
// On Intel hosts (isAmdHost == false), neither predicate executes.
StrixHaloDetectResult detectStrixHaloAndGpt(bool isAmdHost,
                                            const std::vector<PciIdEntry> &pciDevices);

// Mirrors isit_gnr_sp() in New Linux ELF (0x39b1e0):
// hostBridgeVendor == 0x8086 && (count(8086:3258) > 1 || hostBridgeDevice in [0x09a0, 0x09b0]).
// When cpuidLeaf1Eax != 0, disambiguates shared 0x09a2 host-bridge CPUs by Intel family/model:
// returns false for SPR/EMR/ICX (06_8F/CF/6A/6C) and true for GNR-SP/D (06_AD/AE).
bool detectGnrSpR8(std::uint16_t hostBridgeVendor,
                   std::uint16_t hostBridgeDevice,
                   const std::vector<PciIdEntry> &pciDevices,
                   std::uint32_t cpuidLeaf1Eax = 0u);

// Mirrors legacy isit_gnr_sp() in Old Linux ELF (0x390410): count(8086:3258) > 1 only.
bool detectGnrSpLegacy(const std::vector<PciIdEntry> &pciDevices);

// Mirrors R8 checkvrm() (0x44b9e0) Strix Halo ("Pro WS" + EC-SMB 0x42 -> 0x18, else 0)
// and NVL addr 0x40 reg 0x99 IDs (0x2502 -> 0x16; 0x5254/0x5452/0x5202 -> 0x17; else 0x15).
std::uint32_t evaluateCheckVrmR8(bool isStrixHalo,
                                 const std::string &dmiProduct,
                                 bool ecsmb42Present,
                                 bool nvlAddr40Present,
                                 std::uint16_t nvlReg99Word);

// Fail-closed SMBus 0x20 status evaluation (fixes smbus_valid_address_false_positive_on_bus_failure).
// Returns BusError on driver/BAR failure, poll timeout, HOST_BUSY (0x01), BUS_ERR/FAILED (0x18),
// or silent 0x00 without INTR (0x02). Returns Miss ONLY on clean DEV_ERR (0x04) NACK,
// and Hit ONLY on clean INTR (0x02) completion with (status & 0x1d) == 0.
SmbusProbeOutcome evaluateSmbus20Status(bool driverOrMmioOk,
                                        bool barValid,
                                        bool timedOut,
                                        std::uint8_t statusByte);

// Exact legacy MB_SMB::valid_address quirk ((statusByte & 0x1c) == 0), exposed for regression contrast.
bool evaluateLegacySmbus20Quirk(std::uint8_t statusByte);

// ---------------------------------------------------------------------------
// 2. Raw VRM (0x908bf0) Controller Plan, Fractional Scaling & Write-Reject
// ---------------------------------------------------------------------------
constexpr std::size_t RawVrmColumnCount = 7; // VOut, IOut, POut, Temp, VIn, IIn, Pin

struct RawVrmRailSpec {
    std::uint16_t controllerId;
    std::uint8_t address;
    std::uint8_t loopIndex;
    std::string driverName;
    std::string label;
    std::array<double, RawVrmColumnCount> scale;

    RawVrmRailSpec();
    RawVrmRailSpec(std::uint16_t id, std::uint8_t addr, std::uint8_t loop,
                   const std::string &drv, const std::string &lbl,
                   const std::array<double, RawVrmColumnCount> &s);
};

struct RawVrmPlan {
    MenuBoundary boundary;
    std::string detail;
    std::string widgetClass;
    unsigned columnCount;
    bool editable;      // Always false: Raw VRM telemetry is strictly read-only
    bool usesThread2;
    int vrm3701Mode;    // 3 (NVL_I2C_MASTER), 0 (EC-SMB), or -1
    std::vector<RawVrmRailSpec> rails;
    std::vector<std::string> probeEvents;

    RawVrmPlan();
};

RawVrmPlan resolveRawVrmPlan(const MenuRouteCapture &capture);

// Applies per-instance scaling matrix without global-vector aliasing.
// Returns 0 on success, -EINVAL if plan is not WindowsShown or row counts mismatch.
int applyRawVrmScaling(const RawVrmPlan &plan,
                       const std::vector<std::array<double, RawVrmColumnCount>> &rawRows,
                       std::vector<std::array<double, RawVrmColumnCount>> &scaledOut);

// Explicit read-only guard: returns -EINVAL whenever edits is non-empty, 0 when empty.
int rejectRawVrmWrite(const RawVrmPlan &plan, const std::map<std::string, std::string> &edits);

// ---------------------------------------------------------------------------
// 3. Force Sensor (0x908150 vs old 0x8e7540) Specification
// ---------------------------------------------------------------------------
struct ForceSensorSpec {
    MenuEdition edition;
    bool startupVisible;
    std::string menuCaption;
    std::string widgetClass;
    std::string windowTitle;
    std::string chartTitle;
    std::string yAxisTitle;
    bool hasLedModeCombo;
    std::vector<std::string> sensorLabels;

    ForceSensorSpec();
};

ForceSensorSpec resolveForceSensorSpec(MenuEdition edition, const std::string &dmiProduct);

// ---------------------------------------------------------------------------
// 4. Controls -> intel_ctl6::npu_clicked (0x62a700) + Fixed disable_enable_device (0x4d3960)
// ---------------------------------------------------------------------------
struct MockPciSysfsDevice {
    std::string bdf;
    std::string vendorText;
    std::string deviceText;
    bool hasBoundDriver;
    bool hasEnableFile;
    bool readable;

    MockPciSysfsDevice();
    MockPciSysfsDevice(const std::string &bdfVal, const std::string &vText, const std::string &dText,
                       bool bound = true, bool enableFile = true, bool canRead = true);
};

struct SysfsWriteRecord {
    std::string path;
    std::string value;
    int error;

    SysfsWriteRecord(const std::string &p = std::string(),
                     const std::string &v = std::string(),
                     int err = 0)
        : path(p), value(v), error(err) {}
};

class R8SysfsTransport {
public:
    virtual ~R8SysfsTransport() = default;
    virtual int listPciDevices(std::vector<MockPciSysfsDevice> &out) = 0;
    virtual int writeSysfs(const std::string &path, const std::string &value) = 0;
};

struct PciDeviceToggleResult {
    int error;
    bool matched;
    bool wasBound;
    std::string matchedBdf;
    std::string expectedVendor;
    std::string expectedDevice;
    std::vector<SysfsWriteRecord> writes;
    std::string notice;

    PciDeviceToggleResult();
};

// Fixed disable_enable_device: preserves BOTH vendor AND device (fixing original esi clobber
// that compared both against vendor "0x8086") and propagates write_sysfs/close errors.
PciDeviceToggleResult disableEnablePciDevice(R8SysfsTransport &sysfs,
                                             std::uint16_t vendor,
                                             std::uint16_t device,
                                             bool enable);

struct NpuApplyConfig {
    unsigned cpu;
    std::uint16_t npuVendor;
    std::uint16_t npuDevice;
    unsigned maxGetBusyPolls;
    unsigned maxSetBusyPolls;
    std::uint32_t pollDelayUs;
    bool requireApplyConfirmation;
    bool applyConfirmed;

    NpuApplyConfig();
};

struct NpuApplyResult {
    int error;
    int rollbackError;
    bool applied;
    bool unbindPerformed;
    bool msrGetDone;
    bool msrSetDone;
    bool rebindAttempted;
    bool rebindSucceeded;
    std::uint32_t requestedRatio;
    std::uint32_t getReadbackLow;
    std::uint32_t setPayloadLow;
    std::uint32_t setMailboxCmdHigh;
    std::uint32_t setCompletionCode;
    unsigned getPolls;
    unsigned setPolls;
    std::string feedbackTitle;
    std::string feedbackMessage;
    std::vector<SysfsWriteRecord> sysfsWrites;

    NpuApplyResult();
};

// Safe product execution of intel_ctl6::npu_clicked:
// - Validates ratio text strictly (0..255) and requires explicit apply confirmation when enabled.
// - Unbinds 0x8086:0xd71d via fixed disableEnablePciDevice (propagating sysfs errors).
// - Executes bounded GET 0x80000810 poll on MSR 0x150 (never infinite-spins; returns -ETIMEDOUT).
// - Preserves 0x26600 default upper-bit template when (readback & 0xffffff00) == 0.
// - Executes SET 0x80000811 (Domain 8 NPU, fixing old 0x80000111 bug) with bounded completion poll.
// - Attempts rollback rebind if MSR fails after unbind, surfacing rollbackError separately.
// - Reports "Applied!" ONLY when every step including final PCI rebind succeeds.
NpuApplyResult executeNpuRatioApply(const std::string &ratioText,
                                    R8LowLevelBus &bus,
                                    R8SysfsTransport &sysfs,
                                    const NpuApplyConfig &cfg = NpuApplyConfig());

// ---------------------------------------------------------------------------
// 5. Modular Board Panel Registry Hook (Wave Integrator 1-line hookup)
// ---------------------------------------------------------------------------
// Exact signature matching gui/core/board_panel.cpp: using RegistryFn = PanelActionTable (*)();
PanelActionTable r8RouteActions();

} }
