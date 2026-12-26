// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// LinuxElf   = archived old Linux ELF (44598dc8...)
// WindowsPe  = archived original Windows PE (R7 baseline)
// LinuxElfR8 = new Linux ELF (75c193b7..., octool-linux/octool)
enum class MenuEdition { LinuxElf, WindowsPe, LinuxElfR8 };

enum class OriginalMenuAction {
    // Existing R7 8 actions (order & names preserved)
    IntelWBoard,     // actionW790_MB        (old 0x8f0120 -> new 0x911450)
    AmdBoard,        // actionAM5_MB_2       (old 0x8ee5f0 -> new 0x90f8a0)
    IntelZBoard,     // actionADL_MB         (old 0x8e6550 -> new 0x907070)
    MemoryTimings,   // actionMemory_Timings (old 0x8ebd10 -> new 0x90cf80)
    IntelControls,   // actionControls       (old 0x8ec1e0 -> new 0x90d450)
    RawVrm,          // actionVRM            (old 0x8e7e70 -> new 0x908bf0)
    AmdMonitor,      // actionAMD_Monitor    (old 0x8e5c50 -> new 0x906770)
    VermeerPm,       // actionAMD_Vermeer_PM (old 0x8e6310 -> new 0x906e30, unattached)
    // R8.1 additions covering remaining changed actions + permanently unconnected Stress Mem
    ForceSensor,     // actionForce_Sensor   (old 0x8e7540 -> new 0x908150)
    Octvb,           // actionOCTVB          (old 0x8eb690 -> new 0x90c920)
    VfPoints,        // actionVF_Points      (old 0x8ea930 -> new 0x90bb50)
    VClamp,          // actionV_Clamp        (old 0x8ed510 -> new 0x90e780)
    StressMem        // actionStress_Mem     (attached menuAMD pos 24, 0 slots / 0 connects)
};

enum class MenuInvocation { FromMenu, IndependentSlot };
enum class MenuAdmission { Unobserved, Rejected, Accepted };
enum class MenuAvailability { Unobserved, StartupRejected, Unattached, Hidden, Reachable };
enum class MenuBoundary {
    NotInvoked,
    MissingObservation,
    Unsupported,
    BusFault,        // R8.1: SMBus/I2C/EC probe fault; fail closed, never coerced to Hit/Miss
    DialogRejected,  // R8.1: explicit warning/rejection dialog (e.g., NVL OC Lock/Dis, sysfs denied)
    UnconnectedNoOp, // R8.1: attached QAction with 0 connected Qt slots (actionStress_Mem)
    WindowsShown,
    Constructor,
    Branch,
    Unresolved
};

// Explicit 3-value hardware bus probe outcome wrapped in MenuObservation<T>.
// Absent (!present) -> MissingObservation; BusError -> BusFault (fail closed!).
enum class SmbusProbeOutcome { Miss, Hit, BusError };

// An absent observation is different from a captured false, zero or empty value.
template<class T> struct MenuObservation {
    bool present = false;
    T value{};
    MenuObservation() = default;
    MenuObservation(const T &v) : present(true), value(v) {}
};

struct MenuBaseboard { std::string manufacturer, product; };
// The two index bytes come from offsets 4 and 5 of the first ordinary Type 2 record.
// strings contains the record's individual byte strings, in their original order.
MenuBaseboard decodeMenuBaseboard(MenuEdition edition, std::uint8_t manufacturerIndex,
                                  std::uint8_t productIndex, const std::vector<std::string> &strings);

struct MenuRouteCapture {
    MenuEdition edition;
    std::uint16_t pciVendor;
    MenuObservation<MenuBaseboard> baseboard;
    bool fromType2 = false;
    MenuObservation<std::uint16_t> pciDevice;
    MenuObservation<std::uint32_t> vrmCode, topologySpanBytes;
    MenuObservation<std::int32_t> coreCount;
    MenuObservation<bool> nvl, gnr, arl, rkl, hedtFound;
    MenuObservation<bool> linuxTr5Found, linuxShimada;
    MenuObservation<bool> windowsAdmissionBlock, windowsAdmissionNvl, windowsTr5Flag, windowsExtraBoard;
    // R8.1 LinuxElfR8-specific observations (strictly rejected on Old LinuxElf & WindowsPe captures)
    MenuObservation<bool> linuxStrixHalo;                   // GLOBAL_IS_STRIX_HALO (0x1ca3501), PCI 1022:1507
    MenuObservation<SmbusProbeOutcome> nvlSmbusProbe20;     // MB_SMB::valid_address(0x20)
    MenuObservation<SmbusProbeOutcome> rawVrmSmbusProbe;    // Optional explicit Raw VRM SMBus probe
    MenuObservation<std::uint32_t> rawVrmSmbusAddr;         // Explicit probed SMBus address when rawVrmSmbusProbe set
    MenuObservation<std::uint32_t> cpuFamilyModel;          // Optional CPUID family/model selector
    MenuObservation<bool> sysfsWritePermitted;              // Controls -> intel_ctl6::npu_clicked -> write_sysfs
    // Optional deterministic probes for OCTVB, VF Points, Controls NVL get_oc_ok, and Raw VRM EC-SMB paths
    MenuObservation<bool> octvbSupport;
    MenuObservation<bool> ocLock, ocEnable, ocOptIn;
    MenuObservation<bool> vfptPresent, vfptRingPresent;
    MenuObservation<bool> ecsmb48, ecsmb4c, ecsmbB4, ecsmbBe, ecsmbBc, ecsmbAm5Any;
    MenuObservation<bool> vrmBusFault;
    MenuRouteCapture(MenuEdition edition, std::uint16_t vendor) : edition(edition), pciVendor(vendor) {}
};

struct MenuWindow {
    std::string panel, title;
    int member38 = -1;
    int ctorMode = -1; // R8.1: explicit ctor mode arg (e.g., nvl_mb3(3) vs nvl_mb3(0)); -1 = none
    explicit MenuWindow(const std::string &panel, const std::string &title = {},
                        int member = -1, int mode = -1)
        : panel(panel), title(title), member38(member), ctorMode(mode) {}
};

struct OriginalMenuResult {
    MenuAdmission admission = MenuAdmission::Unobserved;
    std::string admissionReason;
    std::vector<std::string> admissionReads;
    MenuAvailability availability = MenuAvailability::Unobserved;
    MenuBoundary boundary = MenuBoundary::NotInvoked;
    std::string detail;
    std::vector<MenuWindow> windows;
    std::vector<std::string> railLabels;
    std::vector<std::string> probeEvents; // R8.1: ordered probe trace
};

OriginalMenuResult routeOriginalMenu(const MenuRouteCapture &capture, OriginalMenuAction action,
                                     MenuInvocation invocation = MenuInvocation::FromMenu);
void decodeR7GlobalRoute(const capture_json::Json &inputs, BoardPanelResult &result,
                         const std::map<std::string, std::string> *overrides = nullptr);
} }
