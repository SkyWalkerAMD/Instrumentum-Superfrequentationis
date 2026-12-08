// SPDX-License-Identifier: GPL-2.0-only
#include "r7_global_route.h"
#include "board_panel.h"
#include "board_tr5.h"
#include "bounded_json.h"
#include "r7_global_host.h"
#include <algorithm>
#include <initializer_list>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

bool contains(const std::string &text, const char *term) { return text.find(term) != std::string::npos; }
bool asusBrand(const std::string &text) {
    return contains(text, "ASUS") || contains(text, "ROG") || contains(text, "STRIX");
}
bool ayw(const std::string &product) {
    return contains(product, "850") && contains(product, "AYW") && contains(product, "OC");
}
bool isAmd(std::uint16_t vendor) { return vendor == 0x1022 || vendor == 0x1002; }
bool windows(const MenuRouteCapture &c) { return c.edition == MenuEdition::WindowsPe; }

std::string type2String(MenuEdition edition, unsigned index, const std::vector<std::string> &strings) {
    if (!index) return "Not Specified";
    if (index > strings.size()) return edition == MenuEdition::LinuxElf ? "<BAD INDEX>" : "BAD_INDEX";
    std::string text = strings[index - 1];
    for (char &c : text) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte > 0x7e) c = '.';
    }
    return text;
}

struct MissingObservation { const char *name; };
template<class T> const T &need(const MenuObservation<T> &observation, const char *name) {
    if (!observation.present) throw MissingObservation{name};
    return observation.value;
}

void admit(const MenuRouteCapture &c, OriginalMenuResult &r) {
    auto record = [&](bool accepted, const char *reason) {
        r.admission = accepted ? MenuAdmission::Accepted : MenuAdmission::Rejected;
        r.admissionReason = reason;
    };
    if (windows(c) && need(c.windowsAdmissionBlock, "windows_admission_block")) {
        record(false, "Windows admission block");
        return;
    }
    r.admissionReads.emplace_back("product");
    const auto &identity = need(c.baseboard, "baseboard identity");
    if (asusBrand(identity.product)) return record(true, "ASUS/ROG/STRIX product");
    if (contains(identity.product, "MANGO")) return record(false, "MANGO product");
    if (contains(identity.product, "OHTANI") || contains(identity.product, "GNR"))
        return record(true, "OHTANI/GNR product");
    r.admissionReads.emplace_back("manufacturer");
    if (!asusBrand(identity.manufacturer)) return record(false, "unrecognized manufacturer");
    // legacy_quirk windows_nvl_asus_manufacturer_skips_vrm: the other two brand arms still call checkvrm.
    if (windows(c) && contains(identity.manufacturer, "ASUS") &&
        need(c.windowsAdmissionNvl, "windows_admission_nvl"))
        return record(true, "ASUS manufacturer with Windows NVL flag");
    r.admissionReads.emplace_back("checkvrm");
    record(need(c.vrmCode, "vrm_code") != 0, "manufacturer and VRM result");
}

struct SlotBinding {
    OriginalMenuAction action;
    const char *name, *elfSlot, *peSlot;
    unsigned methodIndex;
};
const SlotBinding bindings[] = {
    {OriginalMenuAction::IntelWBoard, "actionW790_MB", "0x8f0120", "0xbe5960", 59},
    {OriginalMenuAction::AmdBoard, "actionAM5_MB_2", "0x8ee5f0", "0xbdc3f0", 54},
    {OriginalMenuAction::IntelZBoard, "actionADL_MB", "0x8e6550", "0xbdc040", 44},
    {OriginalMenuAction::MemoryTimings, "actionMemory_Timings", "0x8ebd10", "0xbe0900", 37},
    {OriginalMenuAction::IntelControls, "actionControls", "0x8ec1e0", "0xbddae0", 39},
    {OriginalMenuAction::RawVrm, "actionVRM", "0x8e7e70", "0xbe27d0", 1},
    {OriginalMenuAction::AmdMonitor, "actionAMD_Monitor", "0x8e5c50", "0xbdc9c0", 19},
    {OriginalMenuAction::VermeerPm, "actionAMD_Vermeer_PM", "0x8e6310", "0xbdce60", 31},
};

MenuAvailability availability(MenuAdmission admission, OriginalMenuAction action, bool amd) {
    if (action == OriginalMenuAction::VermeerPm) return MenuAvailability::Unattached;
    if (admission == MenuAdmission::Rejected) return MenuAvailability::StartupRejected;
    if (admission == MenuAdmission::Unobserved) return MenuAvailability::Unobserved;
    if (action == OriginalMenuAction::RawVrm) return MenuAvailability::Reachable;
    const bool amdAction = action == OriginalMenuAction::AmdBoard || action == OriginalMenuAction::AmdMonitor;
    return amdAction == amd ? MenuAvailability::Reachable : MenuAvailability::Hidden;
}

bool tr5(const MenuRouteCapture &c, bool includeShimada) {
    if (windows(c)) {
        if (c.pciVendor == 0x1022 && need(c.pciDevice, "pci_device") == 0x14a4) return true;
        return need(c.windowsTr5Flag, "windows_tr5_flag");
    }
    return need(c.linuxTr5Found, "linux_tr5_found") ||
           (includeShimada && need(c.linuxShimada, "linux_shimada"));
}

bool adl(const MenuRouteCapture &c) {
    return c.pciVendor == 0x8086 && hostBridgeSelectsAdl(c.pciVendor, need(c.pciDevice, "pci_device"));
}

void amdBoard(const MenuRouteCapture &c, OriginalMenuResult &r) {
    if (!isAmd(c.pciVendor)) { r.boundary = MenuBoundary::Unsupported; return; }
    const auto &product = need(c.baseboard, "baseboard identity").product;
    if (matchTr5Board(c.pciVendor, product) != Tr5Board::Unsupported) {
        r.windows.emplace_back("tr5_mb2");
    } else if (tr5(c, true)) {
        r.windows.emplace_back("tr5_mb");
        r.windows.emplace_back("am5_vrm_module", "TR5 VCore0 Tuners", 0x84);
        r.windows.emplace_back("am5_vrm_module", "TR5 VCore1 Tuners", 0x90);
    } else {
        r.windows.emplace_back(ayw(product) ? "am5_mb4" : "am5_mb3");
    }
}

void workstation(const MenuRouteCapture &c, OriginalMenuResult &r) {
    if (isAmd(c.pciVendor)) { r.boundary = MenuBoundary::Unsupported; return; }
    const bool gnr = need(c.gnr, "gnr");
    r.windows.emplace_back(gnr ? "w890_mb" : "w790_mb");
    r.windows.emplace_back(gnr ? "w890_vrm_module" : "w790_vrm_module");
    if (gnr && windows(c)) r.windows.emplace_back("gnr_tuners");
}

void clientBoard(const MenuRouteCapture &c, OriginalMenuResult &r) {
    if (need(c.nvl, "nvl")) {
        if (contains(need(c.baseboard, "baseboard identity").product, "VZEDC")) {
            r.windows.emplace_back("nvl_mb2");
        } else if (windows(c) && (need(c.windowsExtraBoard, "windows_extra_board") ||
                                  need(c.vrmCode, "vrm_code") == 0x17)) {
            r.windows.emplace_back("nvl_mb3");
        } else {
            r.windows.emplace_back("nvl_mb");
            r.windows.emplace_back("nvl_tuners");
        }
    } else if (need(c.arl, "arl")) {
        r.windows.emplace_back("arl_mb");
        if (windows(c)) {
            if (need(c.vrmCode, "vrm_code") == 0x13) r.windows.emplace_back("am5_vrm_module");
            r.windows.emplace_back("arl_tuners");
        }
    } else {
        r.windows.emplace_back("adl_mb");
    }
}

void timing(const MenuRouteCapture &c, OriginalMenuResult &r) {
    if (need(c.nvl, "nvl")) r.windows.emplace_back("nvl_memtime");
    else if (need(c.arl, "arl")) r.windows.emplace_back("arl_memtime");
    else if (need(c.gnr, "gnr")) r.windows.emplace_back("gnr_memtime");
    else if (need(c.rkl, "rkl") || adl(c)) {
        r.windows.emplace_back("intel_memtime");
        if (adl(c)) r.windows.emplace_back("adl_timings");
    } else {
        r.boundary = MenuBoundary::Unsupported;
    }
}

void controls(const MenuRouteCapture &c, OriginalMenuResult &r) {
    if (isAmd(c.pciVendor)) { r.boundary = MenuBoundary::Unsupported; return; }
    if (need(c.nvl, "nvl")) r.windows.emplace_back("intel_ctl6");
    else if (need(c.gnr, "gnr")) r.windows.emplace_back("intel_ctl5");
    else if (need(c.arl, "arl")) r.windows.emplace_back("intel_ctl3");
    else {
        const bool largeNonAdl = need(c.coreCount, "core_count") > 24 && !adl(c);
        r.windows.emplace_back(largeNonAdl || need(c.hedtFound, "hedt_found") ? "intel_ctl2" : "intel_ctl");
    }
    if (!windows(c)) r.boundary = MenuBoundary::Constructor;
}

void rawVrm(const MenuRouteCapture &c, OriginalMenuResult &r) {
    r.boundary = MenuBoundary::Branch;
    if (need(c.nvl, "nvl")) { r.detail = "NVL branch"; return; }
    const auto &product = need(c.baseboard, "baseboard identity").product;
    if (ayw(product)) { r.detail = "AYW branch"; return; }
    const auto vrm = need(c.vrmCode, "vrm_code");
    if (!vrm) { r.boundary = MenuBoundary::Unsupported; r.detail = "VRM not supported!"; return; }
    if (vrm == 0x13 || vrm == 0x14) { r.detail = "dedicated VRM branch"; return; }
    if (tr5(c, true)) { r.detail = "TR5 branch"; return; }
    if (contains(product, "X670") || contains(product, "X870")) {
        r.railLabels = {"VCore", "SOC", "VDDIO", "VMisc"};
        r.detail = "four X670/X870 labels";
    } else {
        r.detail = "next board test";
    }
}

void dispatch(const MenuRouteCapture &c, OriginalMenuAction action, OriginalMenuResult &r) {
    r.boundary = MenuBoundary::WindowsShown;
    switch (action) {
    case OriginalMenuAction::IntelWBoard: return workstation(c, r);
    case OriginalMenuAction::AmdBoard: return amdBoard(c, r);
    case OriginalMenuAction::IntelZBoard: return clientBoard(c, r);
    case OriginalMenuAction::MemoryTimings: return timing(c, r);
    case OriginalMenuAction::IntelControls: return controls(c, r);
    case OriginalMenuAction::RawVrm: return rawVrm(c, r);
    case OriginalMenuAction::AmdMonitor: {
        const bool largeTr5 = tr5(c, false) && need(c.topologySpanBytes, "topology_span_bytes") > 16;
        r.windows.emplace_back(largeTr5 ? "amd_am4" : "amd_am3");
        r.boundary = MenuBoundary::Constructor;
        r.detail = "AMD logger started before the first monitor constructor";
        return;
    }
    case OriginalMenuAction::VermeerPm:
        r.boundary = MenuBoundary::Unresolved;
        r.detail = "The metacall target is known. Panel selection is unobserved.";
        return;
    }
}
}

MenuBaseboard decodeMenuBaseboard(MenuEdition edition, std::uint8_t manufacturerIndex, std::uint8_t productIndex,
                                  const std::vector<std::string> &strings) {
    check(strings.size() <= 255, "Too many SMBIOS Type 2 strings");
    for (const auto &text : strings)
        check(!text.empty() && text.find('\0') == std::string::npos, "Invalid SMBIOS Type 2 string entry");
    return {type2String(edition, manufacturerIndex, strings), type2String(edition, productIndex, strings)};
}

OriginalMenuResult routeOriginalMenu(const MenuRouteCapture &c, OriginalMenuAction action, MenuInvocation invocation) {
    OriginalMenuResult result;
    try {
        admit(c, result);
    } catch (const MissingObservation &missing) {
        result.admissionReason = missing.name;
    }
    result.availability = availability(result.admission, action, isAmd(c.pciVendor));
    if (invocation == MenuInvocation::FromMenu && result.availability != MenuAvailability::Reachable) {
        if (result.availability == MenuAvailability::Unobserved) {
            result.boundary = MenuBoundary::MissingObservation;
            result.detail = result.admissionReason;
        }
        return result;
    }
    try {
        dispatch(c, action, result);
    } catch (const MissingObservation &missing) {
        result.boundary = MenuBoundary::MissingObservation;
        result.detail = missing.name;
    }
    return result;
}
namespace {
// Replayed setupUi/retranslateUi member offsets, owner-menu insertion positions (one-based),
// and the two independent ordinals in the common removeAction/setVisible sequence.
struct FormPosition { int member, menuPosition, removeStep, hideStep; };
struct FormAction {
    const char *name, *caption, *owner;
    FormPosition elf, pe;
};
const FormAction formActions[] = {
    {"actionECSMBUS", "ECSMBUS", "menuECMSBUS", {0x0, 1, 31, 32}, {0x0, 1, 29, 30}},
    {"actionVRM", "Raw VRM", "menuECMSBUS", {0x8, 2, 0, 0}, {0x8, 2, 0, 0}},
    {"AMDcpu", "AMD", "menuAMD", {0x10, 1, 0, 0}, {0x10, 1, 0, 0}},
    {"actionIntel_HEDT", "Intel HEDT", "menuAMD", {0x18, 2, 0, 0}, {0x18, 2, 0, 0}},
    {"actionIntel_HEDT_2", "Intel HEDT", "menuDB_Query", {0x20, 1, 0, 0}, {0x20, 1, 0, 0}},
    {"actionIntel_Mainstream", "Intel Mainstream", "", {0x28, 0, 0, 0}, {0x28, 0, 0, 0}},
    {"actionASP1405_1400", "ASUS VRM", "menuECMSBUS", {0x30, 3, 0, 0}, {0x30, 3, 0, 0}},
    {"actionFIVR_VTargets", "FIVR VTargets", "menuECMSBUS", {0x38, 4, 33, 34}, {0x38, 4, 31, 32}},
    {"actionASUS_ClockGen", "ASUS ClockGen", "menuECMSBUS", {0x40, 5, 35, 36}, {0x40, 5, 33, 34}},
    {"actionVF_Points", "VF Points", "menuAMD", {0x48, 3, 0, 0}, {0x48, 3, 0, 0}},
    {"actionZenith_SOC_VRM", "Zenith SOC VRM", "menuECMSBUS", {0x50, 6, 37, 38}, {0x50, 6, 35, 36}},
    {"actionRaw_SA_VRM", "Raw SA VRM", "menuECMSBUS", {0x58, 7, 39, 40}, {0x58, 7, 37, 38}},
    {"actionSet_Affinity", "Benching Affinity", "menuAMD", {0x60, 4, 0, 0}, {0x60, 4, 0, 0}},
    {"actionBIOS", "BIOS", "menuECMSBUS", {0x68, 8, 41, 42}, {0x68, 8, 39, 40}},
    {"actionNCT_SIO", "NCT SIO", "menuECMSBUS", {0x70, 9, 43, 44}, {0x70, 9, 41, 42}},
    {"actionPCH_SMBUS", "PCH SMBUS", "menuECMSBUS", {0x78, 10, 45, 46}, {0x78, 10, 43, 44}},
    {"actionPECI", "PECI", "menuECMSBUS", {0x80, 11, 47, 48}, {0x80, 11, 45, 46}},
    {"actionFCH_SMBUS", "FCH SMBUS", "", {0x88, 0, 0, 0}, {0x88, 0, 0, 0}},
    {"actionSB_RMI", "SB RMI", "menuECMSBUS", {0x90, 12, 49, 50}, {0x90, 12, 47, 48}},
    {"actionEZValues", "EZValues", "menuECMSBUS", {0x98, 13, 51, 52}, {0x98, 13, 49, 50}},
    {"actionAMD_Monitor", "AMD Monitor", "menuAMD", {0xa0, 5, 0, 0}, {0xa0, 5, 0, 0}},
    {"actionAMD_By_Core_Use", "AMD By Core Use", "menuAMD", {0xa8, 6, 13, 14}, {0xa8, 6, 0, 0}},
    {"actionAMD_XFR_Simulator", "AMD XFR Simulator", "menuAMD", {0xb0, 7, 15, 16}, {0xb0, 7, 0, 0}},
    {"actionAMD_OC_Slipper", "AMD OC Slipper", "menuAMD", {0xb8, 8, 17, 18}, {0xb8, 8, 0, 0}},
    {"actionDie_Sense_Predict", "Die Sense Predict", "menuDB_Query", {0xc0, 2, 23, 25}, {0xc0, 2, 0, 0}},
    {"actionAMD_V_F", "AMD V/F", "menuDB_Query", {0xc8, 3, 0, 0}, {0xc8, 3, 0, 0}},
    {"actionPower_Freq_Chart", "Power Freq Chart", "menuAMD", {0xd0, 9, 0, 0}, {0xd0, 9, 0, 0}},
    {"actionEff_Eval", "Eff Eval", "menuDB_Query", {0xd8, 4, 0, 0}, {0xd8, 4, 0, 0}},
    {"actionIntel_VF", "Intel VF", "menuDB_Query", {0xe0, 5, 0, 0}, {0xe0, 5, 0, 0}},
    {"actionIR3520_on_PCH", "IR3520 on PCH", "menuECMSBUS", {0xe8, 14, 53, 54}, {0xe8, 14, 51, 52}},
    {"actionMPS_on_ECSMB", "MPS on ECSMB", "menuECMSBUS", {0xf0, 15, 55, 56}, {0xf0, 15, 53, 54}},
    {"actionAMD_Vermeer_PM", "AMD Vermeer PM", "", {0xf8, 0, 0, 0}, {0xf8, 0, 0, 0}},
    {"actionDOS_Items", "DOS Items", "menuECMSBUS", {0x100, 16, 0, 0}, {0x100, 16, 0, 0}},
    {"actionOCTVB", "OCTVB", "menuAMD", {0x108, 10, 0, 0}, {0x108, 10, 0, 0}},
    {"actionV_LATCH", "V_LATCH", "menuECMSBUS", {0x110, 17, 0, 0}, {0x110, 17, 0, 0}},
    {"actionClk_Stretch_Detect", "Clk Stretch Detect", "menuAMD", {0x118, 11, 0, 0}, {0x118, 11, 0, 0}},
    {"actionIntel_Perf_Bais", "Intel Perf Bais", "menuAMD", {0x120, 12, 0, 0}, {0x120, 12, 0, 0}},
    {"actionMemory_Timings", "Memory Timings", "menuIntel", {0x128, 1, 0, 0}, {0x128, 1, 0, 0}},
    {"actionMonitoring", "Monitoring", "menuIntel", {0x130, 2, 0, 0}, {0x130, 2, 0, 0}},
    {"actionControls", "Controls", "menuIntel", {0x138, 3, 0, 0}, {0x138, 3, 0, 0}},
    {"actionVF_Curve", "VF Curve", "menuIntel", {0x140, 4, 0, 0}, {0x140, 4, 0, 0}},
    {"actionCommon_DRAM_Tuners", "DRAM Tuners", "menuIntel", {0x148, 5, 24, 26}, {0x148, 5, 23, 24}},
    {"actionIntel_Client", "Intel Client", "menuDB_Query", {0x150, 6, 0, 0}, {0x150, 6, 0, 0}},
    {"actionDDR5_PMIC", "DDR5 PMIC", "menuIntel", {0x158, 6, 0, 0}, {0x158, 6, 0, 0}},
    {"actionADL_MB", "Intel Z MB", "menuECMSBUS", {0x160, 18, 0, 0}, {0x160, 18, 0, 0}},
    {"actionFreq_Validation", "Freq Validation", "menuIntel", {0x168, 7, 27, 28}, {0x168, 7, 25, 26}},
    {"actionV_Clamp", "V_Clamp", "menuECMSBUS", {0x170, 19, 0, 0}, {0x170, 19, 0, 0}},
    {"actionWHEA_Monitor", "WHEA Monitor", "menuAMD", {0x178, 13, 0, 0}, {0x178, 13, 0, 0}},
    {"actionUSB_OSC", "USB OSC", "", {0x180, 0, 5, 6}, {0x180, 0, 0, 0}},
    {"actionOSC_Clamp", "OSC Clamp", "menuECMSBUS", {0x188, 20, 3, 4}, {0x188, 20, 0, 0}},
    {"actionUSB_OSC2", "USB OSC", "menuECMSBUS", {0x190, 21, 21, 22}, {0x190, 21, 0, 0}},
    {"actionHGS", "HGS", "menuIntel", {0x198, 8, 0, 0}, {0x198, 8, 0, 0}},
    {"actionPerf_Metrics", "Perf Metrics", "menuIntel", {0x1a0, 9, 0, 0}, {0x1a0, 9, 0, 0}},
    {"actionDDR5_SPD", "DDR5 SPD", "menuECMSBUS", {0x1a8, 22, 0, 0}, {0x1a8, 22, 0, 0}},
    {"actionAMD_UMC", "AMD UMC", "menuAMD", {0x1b0, 14, 0, 0}, {0x1b0, 14, 0, 0}},
    {"actionAM5_MB_2", "AM5/TR5 MB", "menuECMSBUS", {0x1b8, 23, 0, 0}, {0x1b8, 23, 0, 0}},
    {"actionDDR5_PMIC_2", "DDR5 PMIC", "menuAMD", {0x1c0, 15, 0, 0}, {0x1c0, 15, 0, 0}},
    {"actionGet_AC_LL", "Get AC LL", "menuECMSBUS", {0x1c8, 24, 7, 8}, {0x1c8, 24, 0, 0}},
    {"actionBT_Control", "BT Control", "menuAMD", {0x1d0, 16, 0, 0}, {0x1d0, 16, 0, 0}},
    {"actionVar_EDC", "Customized Algos", "menuECMSBUS", {0x1d8, 25, 0, 0}, {0x1d8, 25, 0, 0}},
    {"actionAM5_VRM_Gamer", "AM5 VRM Gamer", "", {0x1e0, 0, 0, 0}, {0x1e0, 0, 0, 0}},
    {"actionW790_MB", "Intel W MB", "menuECMSBUS", {0x1e8, 26, 0, 0}, {0x1e8, 26, 0, 0}},
    {"actionRing_DOS", "Ring DOS", "menuECMSBUS", {0x1f0, 27, 0, 0}, {0x1f0, 27, 0, 0}},
    {"actionARC_OC", "ARC OC", "menuIntel", {0x1f8, 10, 11, 12}, {0x1f8, 10, 0, 0}},
    {"actionARC_Monitor", "ARC Monitor", "menuIntel", {0x200, 11, 19, 20}, {0x200, 11, 0, 0}},
    {"actionSerial_Mon", "Serial Mon", "menuECMSBUS", {0x208, 28, 29, 30}, {0x208, 28, 27, 28}},
    {"actionDRAM_RGB", "DRAM RGB", "menuECMSBUS", {0x210, 29, 0, 0}, {0x210, 29, 0, 0}},
    {"actionFan_Control", "Fan Control", "menuECMSBUS", {0x218, 30, 0, 0}, {0x218, 30, 0, 0}},
    {"actionCryo_Cooler", "Cryo Cooler", "menuECMSBUS", {0x220, 31, 9, 10}, {0x220, 31, 0, 0}},
    {"actionRW_MSR", "RW MSR", "menuAMD", {0x228, 17, 0, 0}, {0x228, 17, 13, 14}},
    {"actionRW_IOPort", "RW IOPort", "menuAMD", {0x230, 18, 0, 0}, {0x230, 18, 19, 20}},
    {"actionRW_PCI", "RW PCI", "menuAMD", {0x238, 19, 0, 0}, {0x238, 19, 15, 16}},
    {"actionRW_Memory", "RW Memory", "menuAMD", {0x240, 20, 0, 0}, {0x240, 20, 21, 22}},
    {"actionRW_ECRAM", "RW ECRAM", "menuAMD", {0x248, 21, 0, 0}, {0x248, 21, 17, 18}},
    {"actionDIMM_Flex", "DIMM Flex", "menuIntel", {0x250, 12, 0, 0}, {0x250, 12, 0, 0}},
    {"actionStress_Mem", "Stress Mem", "menuAMD", {0x258, 24, 0, 0}, {0x258, 24, 0, 0}},
    {"actionFlash_EC", "Flash EC", "menuECMSBUS", {0x260, 32, 59, 60}, {0x260, 32, 11, 12}},
    {"actionCPU_Report", "CPU Report", "menuIntel", {0x268, 13, 1, 2}, {0x268, 13, 9, 10}},
    {"actionRW_OCMB", "RW OCMB", "menuAMD", {0x270, 22, 0, 0}, {0x270, 22, 5, 6}},
    {"actionRW_PCODE_MB", "RW PCODE_MB", "menuAMD", {0x278, 23, 0, 0}, {0x278, 23, 7, 8}},
    {"actionHeavy_DOS", "Heavy DOS", "menuECMSBUS", {0x280, 33, 0, 0}, {0x280, 33, 0, 0}},
    {"actionSlip_Stream_EC", "Slip Stream EC", "menuECMSBUS", {0x288, 34, 57, 58}, {0x288, 34, 3, 4}},
    {"actionBIOS_Save", "BIOS Save", "menuECMSBUS", {-1, 0, 0, 0}, {0x290, 35, 1, 2}},
    {"actionDDR5_CKD", "DDR5 CKD / RCD", "menuAMD", {0x290, 25, 0, 0}, {-1, 0, 0, 0}},
    {"actionAuto_Tuner", "Auto Tuner", "menuECMSBUS", {-1, 0, 0, 0}, {0x298, 36, 0, 0}},
    {"actionI3C_Master_Slave", "I3C Master Slave", "menuOthers", {0x298, 2, 61, 62}, {0x2b0, 2, 55, 56}},
    {"actionCKD", "DDR5 CKD / RCD", "menuAMD", {-1, 0, 0, 0}, {0x2a0, 25, 0, 0}},
    {"actionForce_Sensor", "Force Sensor", "menuECMSBUS", {0x2a0, 35, 0, 0}, {-1, 0, 0, 0}},
    {"actionCustom_Harness", "Custom Harness", "menuOthers", {0x2a8, 3, 63, 64}, {0x2c8, 3, 57, 58}},
    {"actionGNR_ODT", "GNR ODT", "menuDB_Query", {-1, 0, 0, 0}, {0x2a8, 7, 0, 0}},
    {"actionFont_Size", "Font Size", "menuOthers", {0x2b0, 1, 0, 0}, {0x2d0, 1, 0, 0}},
    {"actionIPF", "IPF", "menuIntel", {-1, 0, 0, 0}, {0x2b8, 14, 0, 0}},
    {"actionForce_Sensor", "Mount Compass", "menuECMSBUS", {-1, 0, 0, 0}, {0x2c0, 37, 0, 0}},
};

const FormPosition &position(const FormAction &action, MenuEdition edition) {
    return edition == MenuEdition::WindowsPe ? action.pe : action.elf;
}

const char *ownerCaption(const std::string &owner) {
    if (owner == "menuECMSBUS") return "Board Functions";
    if (owner == "menuIntel") return "Intel";
    if (owner == "menuAMD") return "CPU";
    if (owner == "menuDB_Query") return "DB Query";
    if (owner == "menuOthers") return "Others";
    return "";
}

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected original menu capture object");
    for (const auto &member : object.members)
        check(std::find(allowed.begin(), allowed.end(), member.first) != allowed.end(),
              "Unknown original menu capture member");
}
const std::string &stringValue(const Json &value) {
    check(value.kind == Json::String, "Expected original menu string");
    return value.text;
}
MenuObservation<bool> flag(const Json &probes, const char *key) {
    if (!probes.has(key)) return {};
    const auto &v = probes.at(key);
    check(v.kind == Json::Boolean, "Expected original menu boolean observation");
    return v.text == "true";
}

std::int32_t signedCount(Json n) {
    check(n.kind == Json::Number && !n.text.empty(), "Expected signed core count");
    if (n.text.front() != '-') return static_cast<std::int32_t>(capture_json::uint(n, INT32_MAX));
    n.text.erase(0, 1);
    const auto magnitude = capture_json::uint(n, 0x80000000u);
    return static_cast<std::int32_t>(-static_cast<std::int64_t>(magnitude));
}
MenuRouteCapture capture(const Json &input, std::uint16_t vendor) {
    const auto &edition = stringValue(input.at("edition"));
    check(edition == "linux" || edition == "windows", "Expected linux or windows menu edition");
    MenuRouteCapture c(edition == "linux" ? MenuEdition::LinuxElf : MenuEdition::WindowsPe, vendor);
    check(!(input.has("dmi") && input.has("smbios_type2")), "Expected one source of baseboard identity");
    if (input.has("dmi")) {
        const auto &dmi = input.at("dmi");
        keys(dmi, {"product", "manufacturer"});
        c.baseboard = MenuBaseboard{stringValue(dmi.at("manufacturer")), stringValue(dmi.at("product"))};
    }
    if (input.has("smbios_type2")) {
        const auto &record = input.at("smbios_type2");
        keys(record, {"manufacturer_index","product_index","strings"});
        const auto manufacturer = static_cast<std::uint8_t>(capture_json::uint(record.at("manufacturer_index"), 255));
        const auto product = static_cast<std::uint8_t>(capture_json::uint(record.at("product_index"), 255));
        const auto &list = record.at("strings");
        check(list.kind == Json::Array && list.items.size() <= 255, "Expected SMBIOS Type 2 string set");
        std::vector<std::string> strings;
        for (const auto &s : list.items) strings.push_back(stringValue(s));
        c.baseboard = decodeMenuBaseboard(c.edition, manufacturer, product, strings);
        c.fromType2 = true;
    }
    if (!input.has("probes")) return c;
    const auto &p = input.at("probes");
    keys(p, {"pci_device","vrm_code","nvl","gnr","arl","rkl","hedt_found","core_count","topology_span_bytes",
             "linux_tr5_found","linux_shimada","windows_admission_block","windows_admission_nvl",
             "windows_tr5_flag","windows_extra_board"});
    if (p.has("pci_device")) c.pciDevice = static_cast<std::uint16_t>(capture_json::uint(p.at("pci_device"), 65535));
    if (p.has("vrm_code")) c.vrmCode = capture_json::uint(p.at("vrm_code"), UINT32_MAX);
    if (p.has("topology_span_bytes")) c.topologySpanBytes = capture_json::uint(p.at("topology_span_bytes"), UINT32_MAX);
    if (p.has("core_count")) c.coreCount = signedCount(p.at("core_count"));
    c.nvl = flag(p, "nvl");
    c.gnr = flag(p, "gnr");
    c.arl = flag(p, "arl");
    c.rkl = flag(p, "rkl");
    c.hedtFound = flag(p, "hedt_found");
    c.linuxTr5Found = flag(p, "linux_tr5_found");
    c.linuxShimada = flag(p, "linux_shimada");
    c.windowsAdmissionBlock = flag(p, "windows_admission_block");
    c.windowsAdmissionNvl = flag(p, "windows_admission_nvl");
    c.windowsTr5Flag = flag(p, "windows_tr5_flag");
    c.windowsExtraBoard = flag(p, "windows_extra_board");
    if (windows(c))
        check(!c.linuxTr5Found.present && !c.linuxShimada.present, "Linux family observation in Windows menu");
    else
        check(!c.windowsAdmissionBlock.present && !c.windowsAdmissionNvl.present &&
              !c.windowsTr5Flag.present && !c.windowsExtraBoard.present, "Windows observation in Linux menu");
    return c;
}

std::string join(const std::vector<std::string> &items) {
    std::string out;
    for (const auto &item : items) {
        if (!out.empty()) out += ", ";
        out += item;
    }
    return out;
}
void field(BoardPanelResult &r, const std::string &name, const std::string &label, const std::string &value) {
    r.fields.emplace_back(name, label, value, value);
}
const char *stateName(MenuAvailability state) {
    switch (state) {
    case MenuAvailability::Reachable: return "reachable";
    case MenuAvailability::Hidden: return "hidden";
    case MenuAvailability::Unattached: return "unattached";
    case MenuAvailability::StartupRejected: return "startup rejected";
    case MenuAvailability::Unobserved: return "unobserved";
    }
    return "unobserved";
}
const char *boundaryName(MenuBoundary state) {
    switch (state) {
    case MenuBoundary::NotInvoked: return "not invoked";
    case MenuBoundary::MissingObservation: return "missing observation";
    case MenuBoundary::Unsupported: return "unsupported";
    case MenuBoundary::WindowsShown: return "windows shown";
    case MenuBoundary::Constructor: return "constructor boundary";
    case MenuBoundary::Branch: return "branch boundary";
    case MenuBoundary::Unresolved: return "unresolved";
    }
    return "unresolved";
}
void identityFields(const MenuRouteCapture &c, const OriginalMenuResult &route, BoardPanelResult &r) {
    field(r, "edition", "Original edition", windows(c) ? "Windows PE" : "Linux ELF");
    if (c.baseboard.present) {
        r.dmiProduct = c.baseboard.value.product;
        field(r, "identity_source", "Baseboard identity source", c.fromType2 ? "SMBIOS Type 2" : "captured DMI getters");
        field(r, "dmi_product", "Baseboard product", c.baseboard.value.product);
        field(r, "dmi_manufacturer", "Baseboard manufacturer", c.baseboard.value.manufacturer);
    }
    const char *admission = route.admission == MenuAdmission::Accepted ? "accepted" :
                            route.admission == MenuAdmission::Rejected ? "rejected" : "unobserved";
    field(r, "admission", "Constructor admission", admission);
    field(r, "admission_reason", "Admission decision or missing observation", route.admissionReason);
    field(r, "admission_reads", "Admission observations in order", join(route.admissionReads));
}
const SlotBinding *binding(const std::string &name) {
    for (const auto &b : bindings) if (name == b.name) return &b;
    return nullptr;
}
const FormAction *formAction(const std::string &name, MenuEdition edition) {
    for (const auto &f : formActions)
        if (position(f, edition).member >= 0 && name == f.name) return &f;
    return nullptr;
}
void routeFields(const MenuRouteCapture &c, const SlotBinding &b, MenuInvocation invocation, BoardPanelResult &r) {
    const auto route = routeOriginalMenu(c, b.action, invocation);
    identityFields(c, route, r);
    const auto &f = *formAction(b.name, c.edition);
    field(r, "menu_action", "Original QAction", b.name);
    field(r, "menu_caption", "Action caption", f.caption);
    field(r, "menu_owner", "Owning menu", f.owner);
    field(r, "method_index", "Qt metacall index", std::to_string(b.methodIndex));
    field(r, "slot_rva", "Original slot RVA", windows(c) ? b.peSlot : b.elfSlot);
    field(r, "normal_menu", "Normal menu reachability", stateName(route.availability));
    field(r, "invocation", "Capture invocation", invocation == MenuInvocation::FromMenu ? "menu" : "slot");
    field(r, "slot_boundary", "Observed execution boundary", boundaryName(route.boundary));
    if (!route.detail.empty()) field(r, "slot_detail", "Branch or missing observation", route.detail);
    field(r, "window_count", "Observed window sequence length", std::to_string(route.windows.size()));
    for (std::size_t i = 0; i < route.windows.size(); ++i) {
        const auto &w = route.windows[i];
        const auto index = std::to_string(i + 1);
        field(r, "window_" + index, "Window " + index, w.panel);
        if (!w.title.empty()) {
            field(r, "window_" + index + "_title", "Window " + index + " title", w.title);
            field(r, "window_" + index + "_selector", "Window " + index + " member +0x38", std::to_string(w.member38));
        }
    }
    if (!route.railLabels.empty()) field(r, "rail_labels", "Original VRM labels", join(route.railLabels));
    r.detail = "Normal menu reachability and the captured slot boundary are shown separately.";
}

void startup(const Json &input, const MenuRouteCapture &c, BoardPanelResult &r) {
    OriginalMenuResult start;
    try { admit(c, start); }
    catch (const MissingObservation &missing) { start.admissionReason = missing.name; }
    identityFields(c, start, r);
    std::string object = input.has("object_name") ? stringValue(input.at("object_name")) : "";
    if (object.empty()) object = "MainWindow";
    field(r, "form_size", "Original initial form size", "400 x 300");
    field(r, "initial_title", "Translated initial title", "MainWindow");
    field(r, "auto_connect_receiver", "connectSlotsByName receiver", object);
    field(r, "window_title", "Main window title", "Work Tool");
    std::vector<const FormAction *> actions;
    int attached = 0, filterSteps = 0;
    for (const auto &f : formActions) {
        const auto &pos = position(f, c.edition);
        if (pos.member < 0) continue;
        actions.push_back(&f);
        if (f.owner[0]) ++attached;
        filterSteps = std::max(filterSteps, std::max(pos.removeStep, pos.hideStep));
    }
    std::sort(actions.begin(), actions.end(), [&](const FormAction *a, const FormAction *b) {
        return position(*a, c.edition).member < position(*b, c.edition).member;
    });
    field(r, "action_count", "QActions created", std::to_string(actions.size()));
    field(r, "attached_count", "QActions attached to a menu", std::to_string(attached));
    const bool filtered = start.admission == MenuAdmission::Accepted;
    field(r, "common_filter_steps", "Common removeAction and hide calls",
          filtered ? std::to_string(filterSteps) : start.admission == MenuAdmission::Rejected ? "0" : "unobserved");
    if (input.has("selected_action")) {
        const auto &name = stringValue(input.at("selected_action"));
        const auto *f = formAction(name, c.edition);
        check(f, "QAction is absent from the selected edition's startup form");
        const auto &pos = position(*f, c.edition);
        field(r, "menu_action", "Inspected QAction", name);
        field(r, "menu_caption", "Action caption", f->caption);
        field(r, "menu_owner", "Generated menu attachment", f->owner);
        field(r, "menu_position", "One-based position in owner menu", pos.menuPosition ? std::to_string(pos.menuPosition) : "unattached");
        field(r, "ui_offset", "QAction form member offset in bytes", std::to_string(pos.member));
        if (filtered && pos.hideStep) {
            // legacy_quirk startup_remove_action_targets_central_widget: the owning menu retains the action.
            field(r, "remove_receiver", "removeAction receiver", "centralWidget");
            field(r, "remove_step", "Common removeAction call ordinal", std::to_string(pos.removeStep));
            field(r, "hide_step", "Common setVisible(false) call ordinal", std::to_string(pos.hideStep));
            field(r, "owner_after_remove", "Menu attachment after centralWidget removal", f->owner);
            field(r, "common_visibility", "Common visibility setter", "hidden");
            if (!windows(c)) field(r, "common_enabled", "Linux QAction::isEnabled after hide", "false");
        } else {
            field(r, "common_visibility", "Common visibility setter",
                  filtered ? "untouched" : start.admission == MenuAdmission::Rejected ? "not reached" : "unobserved");
        }
        if (const auto *b = binding(name))
            field(r, "normal_menu", "Normal menu reachability", stateName(availability(start.admission, b->action, isAmd(c.pciVendor))));
    }
    for (const auto *f : actions) {
        const std::string path = f->owner[0] ? std::string(ownerCaption(f->owner)) + " > " + f->caption : f->caption;
        r.fields.emplace_back(f->name, f->name, f->owner, path);
    }
    r.detail = "The form lists original QAction objects and menu attachments in member order.";
}
}

void decodeR7GlobalRoute(const Json &input, BoardPanelResult &r, const std::map<std::string, std::string> *overrides) {
    check(r.board == "global" && (!overrides || overrides->empty()), "Expected read-only global menu capture");
    r.panel = "MainWindow";
    if (r.action == "startup-menu") {
        keys(input, {"edition", "smbios_type2", "dmi", "probes", "object_name", "selected_action"});
        startup(input, capture(input, r.pciVendor), r);
        return;
    }
    check(r.action == "menu-route", "Unknown global menu action");
    keys(input, {"edition", "smbios_type2", "dmi", "probes", "selected_action", "invocation"});
    const auto *b = binding(stringValue(input.at("selected_action")));
    check(b, "Expected a recovered original menu slot");
    const auto &invocation = stringValue(input.at("invocation"));
    check(invocation == "menu" || invocation == "slot", "Expected menu or independent slot invocation");
    routeFields(capture(input, r.pciVendor), *b,
                invocation == "menu" ? MenuInvocation::FromMenu : MenuInvocation::IndependentSlot, r);
}
} }
