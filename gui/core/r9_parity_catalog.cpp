// SPDX-License-Identifier: GPL-2.0-only
#include "r9_parity_catalog.h"

namespace octool { namespace core {

namespace {

R9ParityEntry makeEntry(const char *featureId,
                        const char *domain,
                        const char *title,
                        const char *guiTabGroup,
                        const char *guiObjectName,
                        const char *cliCommand,
                        const std::vector<std::string> &cliSubcommands,
                        bool supportsLive,
                        bool supportsOffline,
                        R9WriteSafety safety) {
    R9ParityEntry e;
    e.featureId = featureId;
    e.domain = domain;
    e.title = title;
    e.guiTabGroup = guiTabGroup;
    e.guiObjectName = guiObjectName;
    e.cliCommand = cliCommand;
    e.cliSubcommands = cliSubcommands;
    e.supportsLive = supportsLive;
    e.supportsOffline = supportsOffline;
    e.safety = safety;
    return e;
}

std::vector<R9ParityEntry> buildCatalog() {
    std::vector<R9ParityEntry> v;
    v.reserve(27);

    // -----------------------------------------------------------------------
    // D01: R8.3 Live Motherboard, Pressure, RGB & AM5/TR5 Panels (9 panels)
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d01.gpt_mb", "D01",
        "Strix Halo Motherboard Tuning (gpt_mb)",
        "R8.3 Board & Sensor", "r9D01GptMbPanel", "r9-gpt-mb",
        {"probe", "refresh", "apply-voltages", "apply-ocp", "apply-vlimits"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d01.nvl_mb3_i2c", "D01",
        "Nova Lake I2C Motherboard Tuning (nvl_mb3 mode 3)",
        "R8.3 Board & Sensor", "r9D01NvlMb3I2cPanel", "r9-nvl-mb3-i2c",
        {"refresh", "apply-voltages", "apply-tuning", "save-vro", "load-vro"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d01.nvl_mb3_ecsmb", "D01",
        "Nova Lake EC-SMB Motherboard Tuning (nvl_mb3 mode 0)",
        "R8.3 Board & Sensor", "r9D01NvlMb3EcSmbPanel", "r9-nvl-mb3-ecsmb",
        {"refresh", "apply-voltages", "apply-tuning", "save-vro", "load-vro"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d01.mount_compass", "D01",
        "Mount Compass 8-Zone Pressure Monitor (NVLPressureChart)",
        "R8.3 Board & Sensor", "r9D01MountCompassPanel", "r9-mount-compass",
        {"poll", "spec"},
        true, true, R9WriteSafety::ReadOnly));

    v.push_back(makeEntry(
        "r9.d01.force_sensor_4zone", "D01",
        "Force Sensor 4-Zone Legacy Compatibility",
        "R8.3 Board & Sensor", "r9D01ForceSensorPanel", "r9-force-sensor",
        {"poll", "spec", "led-get", "led-set"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d01.dram_rgb", "D01",
        "ENE Aura DRAM RGB Controller (dimm_rgb)",
        "R8.3 Board & Sensor", "r9D01DramRgbPanel", "r9-dram-rgb",
        {"probe", "apply", "dark"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d01.am5_tuners", "D01",
        "AM5 / TRX50 Tuners (am5_tuners)",
        "R8.3 Board & Sensor", "r9D01Am5TunersPanel", "r9-am5-tuners",
        {"refresh", "apply", "meta"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d01.tr5_vrm0", "D01",
        "TR5 VCore0 VRM Module (am5_vrm_module @ 0x84)",
        "R8.3 Board & Sensor", "r9D01Tr5Vrm0Panel", "r9-tr5-vrm0",
        {"init", "refresh", "apply-rail"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d01.tr5_vrm1", "D01",
        "TR5 VCore1 VRM Module (am5_vrm_module @ 0x90)",
        "R8.3 Board & Sensor", "r9D01Tr5Vrm1Panel", "r9-tr5-vrm1",
        {"init", "refresh", "apply-rail"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    // -----------------------------------------------------------------------
    // D02: R8.3 Live OS-Device Telemetry & Serial Panels (4 panels)
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d02.arc_monitor", "D02",
        "Intel ARC GPU Monitor (arc_pm0 / IGCL + DRM sysfs)",
        "R8.3 OS Devices", "r9D02ArcMonitorPanel", "r9-arc-monitor",
        {"open", "refresh"},
        true, true, R9WriteSafety::ReadOnly));

    v.push_back(makeEntry(
        "r9.d02.cryo_cooler", "D02",
        "Intel Cryo Cooler Controller (intel_cryo_cooler)",
        "R8.3 OS Devices", "r9D02CryoCoolerPanel", "r9-cryo-cooler",
        {"ports", "telemetry", "heartbeat", "apply", "reset"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d02.serial_monitor", "D02",
        "Serial Monitor, SVI Decoder & Slew Rate Analyzer (serial_mon)",
        "R8.3 OS Devices", "r9D02SerialMonitorPanel", "r9-serial-monitor",
        {"ports", "send", "record", "svi-decode", "slew-rate"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d02.whea_monitor", "D02",
        "WHEA / Linux MCE & EDAC Error Monitor (whea_monitor)",
        "R8.3 OS Devices", "r9D02WheaMonitorPanel", "r9-whea-monitor",
        {"poll", "parse"},
        true, true, R9WriteSafety::ReadOnly));

    // -----------------------------------------------------------------------
    // D03: R8.4-S01 Low-Level RW Debug Suite (8 tools)
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d03.rw_debug", "D03",
        "Low-Level RW Debug Suite (MSR/IO/PCI/MMIO/EC/OCMB/BIOSMB)",
        "Debug Tools", "r9D03RwDebugPanel", "r9-rw-debug",
        {"msr-read", "msr-write", "io-read", "io-write",
         "pci-read", "pci-write", "mem-read", "mem-write",
         "ecram-read", "ecram-write", "ocmb-read", "ocmb-write",
         "biosmb-read", "biosmb-write"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    // -----------------------------------------------------------------------
    // D04: R8.4-S02a Raw VRM Monitors (RO) + Board VRM/Clamp/DOS/Fan/MB
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d04.vrm_monitor", "D04",
        "Raw VRM Telemetry Monitors (vrmread/am5/free/ecram/zenith, Read-Only)",
        "Board & VRM", "r9D04VrmMonitorPanel", "r9-vrm-monitor",
        {"vrmread", "vrmread-am5", "vrmread-free", "vrmread-ecram", "vrmzenith"},
        true, true, R9WriteSafety::ReadOnly));

    v.push_back(makeEntry(
        "r9.d04.board_vrm_tuning", "D04",
        "ASUS VRM, VClamp/VLatch, DOS/DynEDC, Fan Control & Extended Intel MB",
        "Board & VRM", "r9D04BoardVrmTuningPanel", "r9-board-vrm",
        {"asusvrm", "vclamp", "vlatch", "dos", "heavy-dos", "ring-dos",
         "dyn-edc", "fan-read", "fan-apply", "adl-mb", "arl-mb", "nvl-mb"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    // -----------------------------------------------------------------------
    // D05: R8.4-S02b Engineering/Bus Tools + HardBlocked Flash EC
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d05.board_eng", "D05",
        "Bus Engineering (EC/PCH SMBus, SIO, PECI, SB-RMI, ClkGen, FIVR, Osc, AC-LL)",
        "Engineering", "r9D05BoardEngPanel", "r9-board-eng",
        {"ecsmb", "pchsmb", "nct-sio", "peci", "sbrmi", "clkgen", "fivr",
         "ezvalues", "bios-cap", "legacy-vrm", "mps2971", "usb-osc",
         "osc-clamp", "get-ac-ll", "slipstream-ec"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d05.flashec", "D05",
        "Flash EC (H01 Hard-Blocked on Live Hardware; Offline Inspection Only)",
        "Engineering", "r9D05FlashEcPanel", "r9-flashec",
        {"status", "inspect", "patch-offline"},
        false, true, R9WriteSafety::HardBlocked));

    // -----------------------------------------------------------------------
    // D06: R8.4-S03 AMD OC Suite, Strix Halo PM & Granite/TR5 Gaps
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d06.amd_oc", "D06",
        "AMD OC Suite (cpufunctions, Strix Halo PM, CPPC, Slip, ByCore, XFR, amdvf)",
        "AMD OC", "r9D06AmdOcPanel", "r9-amd-oc",
        {"detect", "strix-pm", "cpufunctions", "percore-cppc", "clkstretch",
         "slip", "bycore", "xfr-sim", "amdvf", "granite-audit", "tr5-fallback"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    // -----------------------------------------------------------------------
    // D07: R8.4-S04a Intel Controls (ADL/ARL/GNR/NVL) & Intel Board Gaps
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d07.intel_ctl", "D07",
        "Intel Controls Suite (intel_ctl..6, Nova Lake CPU, GNR VID, NPU/NGU/GT)",
        "Intel Controls", "r9D07IntelCtlPanel", "r9-intel-ctl",
        {"launch-audit", "nvl-status", "gnr-vidtable", "apply-voltage",
         "apply-ratios", "apply-fabric", "apply-npu", "apply-ngu", "apply-gt",
         "water-preset", "profile-save", "profile-load", "w790-w890-z790"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    // -----------------------------------------------------------------------
    // D08: R8.4-S04b Intel XOC, Live PM Monitors (PM0/2/3) & Perf Bias Tools
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d08.xoc_pm_tools", "D08",
        "Intel XOC (ADL/ARL/GNR/NVL), Live PM0/2/3 Monitors, Perf Bias & Arc OC",
        "Intel XOC & PM", "r9D08XocPmToolsPanel", "r9-intel-xoc-pm",
        {"adl-xoc", "arl-xoc", "gnr-xoc", "nvl-xoc", "pm0", "pm2", "pm3",
         "perfbias", "arc-oc", "hgs", "perf-metrics", "hedt-tools"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    // -----------------------------------------------------------------------
    // D09: R8.4-S05 Intel OCTVB (1-5), V/F Points, DieSense & VF Curve
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d09.octvb_vf", "D09",
        "Intel OCTVB (1-5), V/F Points (Client/ARL/NVL), DieSense & VF Curve",
        "Intel V/F & TVB", "r9D09OctvbVfPanel", "r9-octvb-vf",
        {"octvb-read", "octvb-write", "octvb-boost", "vf-read", "vf-write",
         "diesense-propose", "vf-curve", "vf-trace", "oc-gate"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    // -----------------------------------------------------------------------
    // D10: R8.4-S06 Memory & DDR5 Subsystem (SPD/PMIC/CKD/RCD/Flex/Timings)
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d10.ddr5_mem", "D10",
        "DDR5 Memory Suite (SPD, PMIC, CKD, RCD, DIMM Flex, Timings, Tuners)",
        "Memory & DDR5", "r9D10Ddr5MemPanel", "r9-ddr5-mem",
        {"spd-read", "spd-write", "spd-decode", "pmic-read", "pmic-write",
         "pmic-raw", "ckd-read", "ckd-write", "rcd-read", "rcd-write",
         "rcd-errors", "dimm-flex", "memtime", "dram-tuners"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    // -----------------------------------------------------------------------
    // D11: R8.4-S07 UI Plotters, Font Control, Affinity/Hotkeys & PF Monitor
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d11.ui_util", "D11",
        "UI Plotters, Font Control, Affinity/Hotkeys & PF/VClamp Monitor",
        "Monitoring & Utility", "r9D11UiUtilPanel", "r9-ui-util",
        {"font-size", "plot-export", "affinity-list", "affinity-apply",
         "affinity-oc", "pf-monitor", "vclamp-monitor", "intel-temp-freq"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    // -----------------------------------------------------------------------
    // D12: R8.4-S08 Predictive DB Models + R8.4-S09 Bluetooth Remote Telemetry
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d12.db_query", "D12",
        "Predictive DB Query Suite (DieSense, EffEval, IntelVF, HEDT, Client)",
        "Analytics & Remote", "r9D12DbQueryPanel", "r9-db-query",
        {"diesense", "eff-eval", "intelvf", "hedt-query", "intel-client"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    v.push_back(makeEntry(
        "r9.d12.bt_remote", "D12",
        "Bluetooth Remote Telemetry & Opcode 0-3 Protocol",
        "Analytics & Remote", "r9D12BtRemotePanel", "r9-bt-remote",
        {"status", "encode", "decode", "session"},
        true, true, R9WriteSafety::ReadOnly));

    // -----------------------------------------------------------------------
    // D13: R8.4-S10 I3C Master/Slave, Wizard FSM & Register Grid
    // -----------------------------------------------------------------------
    v.push_back(makeEntry(
        "r9.d13.i3c_suite", "D13",
        "I3C Master/Slave, Wizard FSM, Register Grid & Protocol Decoder",
        "I3C Bus", "r9D13I3cSuitePanel", "r9-i3c",
        {"wizard", "master-init", "master-tx", "master-ccc",
         "slave-status", "slave-tx", "slave-rx", "grid",
         "decode-error", "decode-entdaa"},
        true, true, R9WriteSafety::ExplicitApplyConfirm));

    return v;
}

} // namespace

const char *r9WriteSafetyName(R9WriteSafety safety) {
    switch (safety) {
    case R9WriteSafety::ReadOnly:
        return "read_only";
    case R9WriteSafety::ExplicitApplyConfirm:
        return "explicit_apply_confirm";
    case R9WriteSafety::HardBlocked:
        return "hard_blocked";
    }
    return "unknown";
}

const std::vector<R9ParityEntry> &listR9ParityEntries() {
    static const std::vector<R9ParityEntry> kEntries = buildCatalog();
    return kEntries;
}

const R9ParityEntry *findR9ParityByFeatureId(const std::string &featureId) {
    const auto &entries = listR9ParityEntries();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].featureId == featureId) return &entries[i];
    }
    return nullptr;
}

const R9ParityEntry *findR9ParityByCliCommand(const std::string &cliCommand) {
    const auto &entries = listR9ParityEntries();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].cliCommand == cliCommand) return &entries[i];
    }
    return nullptr;
}

const R9ParityEntry *findR9ParityByGuiObject(const std::string &guiObjectName) {
    const auto &entries = listR9ParityEntries();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].guiObjectName == guiObjectName) return &entries[i];
    }
    return nullptr;
}

std::vector<const R9ParityEntry *> listR9ParityByDomain(const std::string &domain) {
    std::vector<const R9ParityEntry *> out;
    const auto &entries = listR9ParityEntries();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].domain == domain) out.push_back(&entries[i]);
    }
    return out;
}

} } // namespace octool::core
