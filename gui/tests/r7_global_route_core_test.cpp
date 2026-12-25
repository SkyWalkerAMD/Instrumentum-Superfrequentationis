// SPDX-License-Identifier: GPL-2.0-only
#include "../core/r7_global_route.h"
#include "../core/board_panel.h"
#include "../core/bounded_json.h"
#include <cassert>
#include <iostream>

namespace {
using namespace octool::core;
using A = OriginalMenuAction;
using capture_json::Json;
unsigned typedCases = 0, captureCases = 0, rejects = 0;

MenuRouteCapture board(MenuEdition ed, std::uint16_t vendor, const std::string &product) {
    MenuRouteCapture c(ed, vendor);
    c.baseboard = MenuBaseboard{"ASUSTeK COMPUTER INC.", product};
    c.pciDevice = 0;
    c.vrmCode = 1;
    c.nvl = c.arl = c.gnr = c.rkl = c.hedtFound = false;
    c.coreCount = 24;
    c.topologySpanBytes = 16;
    c.linuxTr5Found = c.linuxShimada = false;
    c.windowsAdmissionBlock = c.windowsAdmissionNvl = c.windowsTr5Flag = c.windowsExtraBoard = false;
    return c;
}
MenuRouteCapture boardR8(std::uint16_t vendor, const std::string &product) {
    MenuRouteCapture c = board(MenuEdition::LinuxElfR8, vendor, product);
    c.linuxStrixHalo = false;
    c.nvlSmbusProbe20 = SmbusProbeOutcome::Miss;
    c.octvbSupport = true;
    c.ocLock = false;
    c.ocEnable = true;
    c.ocOptIn = true;
    c.vfptPresent = true;
    c.vfptRingPresent = true;
    return c;
}
OriginalMenuResult route(const MenuRouteCapture &c, A a, bool direct = false) {
    ++typedCases;
    return routeOriginalMenu(c, a, direct ? MenuInvocation::IndependentSlot : MenuInvocation::FromMenu);
}
void panels(const OriginalMenuResult &out, std::initializer_list<const char *> expected) {
    assert(out.windows.size() == expected.size());
    std::size_t i = 0;
    for (const auto *name : expected) assert(out.windows.at(i++).panel == name);
}
void boards() {
    for (const auto ed : {MenuEdition::LinuxElf, MenuEdition::WindowsPe}) {
        const bool pe = ed == MenuEdition::WindowsPe;
        auto c = board(ed, 0x8086, "Pro WS W790-ACE");
        for (const char *name : {"Pro WS W790-ACE", "Pro WS W890E-SAGE SE", "ROG MAXIMUS Z790 HERO"}) {
            c.baseboard.value.product = name;
            for (bool gnr : {false, true}) {
                c.gnr = gnr;
                const auto w = route(c, A::IntelWBoard);
                assert(w.availability == MenuAvailability::Reachable);
                if (!gnr) panels(w, {"w790_mb", "w790_vrm_module"});
                else if (pe) panels(w, {"w890_mb", "w890_vrm_module", "gnr_tuners"});
                else panels(w, {"w890_mb", "w890_vrm_module"});
            }
        }
        c.pciVendor = 0xffff;
        panels(route(c, A::IntelWBoard), pe ? std::initializer_list<const char *>{"w890_mb", "w890_vrm_module", "gnr_tuners"}
                                              : std::initializer_list<const char *>{"w890_mb", "w890_vrm_module"});
        for (const auto vendor : {0x1022, 0x1002}) {
            c.pciVendor = static_cast<std::uint16_t>(vendor);
            for (const char *name : {"Pro WS WRX90E-SAGE SE", "Pro WS TRX50-SAGE WIFI", "TRX50 WRX90E", "WRX90EX"}) {
                c.baseboard.value.product = name;
                panels(route(c, A::AmdBoard), {"tr5_mb2"});
                assert(route(c, A::IntelWBoard).boundary == MenuBoundary::NotInvoked);
                assert(route(c, A::IntelWBoard, true).boundary == MenuBoundary::Unsupported);
                panels(route(c, A::IntelZBoard, true), {"adl_mb"});
            }
            for (const char *name : {"wrx90e", "WRX90", "trx50", "850 AYw OC", "ProArt X870E-CREATOR WIFI"}) {
                c.baseboard.value.product = name;
                panels(route(c, A::AmdBoard), {"am5_mb3"});
            }
            c.baseboard.value.product = "OC and AYW and 850";
            panels(route(c, A::AmdBoard), {"am5_mb4"});
        }
        c.baseboard.value.product = "trx50";
        c.pciDevice = 0x14a4;
        c.linuxTr5Found = true;
        c.pciVendor = 0x1002;
        const auto vendorAlias = route(c, A::AmdBoard);
        if (pe) panels(vendorAlias, {"am5_mb3"});
        else panels(vendorAlias, {"tr5_mb","am5_vrm_module","am5_vrm_module"});
        c.pciVendor = 0x1022;
        const auto fallback = route(c, A::AmdBoard);
        panels(fallback, {"tr5_mb", "am5_vrm_module", "am5_vrm_module"});
        assert(fallback.windows[1].title == "TR5 VCore0 Tuners" && fallback.windows[1].member38 == 0x84);
        assert(fallback.windows[2].title == "TR5 VCore1 Tuners" && fallback.windows[2].member38 == 0x90);
        for (unsigned span : {0u, 16u, 17u, 20u, 24u}) {
            c.topologySpanBytes = span;
            const auto mon = route(c, A::AmdMonitor);
            panels(mon, {span <= 16 ? "amd_am3" : "amd_am4"});
            assert(mon.boundary == MenuBoundary::Constructor);
        }
        c.linuxTr5Found = false;
        c.linuxShimada = true;
        c.windowsTr5Flag = true;
        c.pciDevice = 0;
        panels(route(c, A::AmdMonitor), {pe ? "amd_am4" : "amd_am3"});
        panels(route(c, A::AmdBoard), {"tr5_mb", "am5_vrm_module", "am5_vrm_module"});
        c.baseboard.value.product = "ProArt X870E-CREATOR WIFI";
        assert(route(c, A::RawVrm).detail == "TR5 branch");
        c.linuxShimada = c.windowsTr5Flag = false;
        assert(route(c, A::RawVrm).railLabels == std::vector<std::string>({"VCore", "SOC", "VDDIO", "VMisc"}));
        c.baseboard.value.product = "X870 850 AYW OC";
        assert(route(c, A::RawVrm).detail == "AYW branch");
        c.baseboard.value.product = "ROG x870";
        assert(route(c, A::RawVrm).detail == "next board test");
        c.vrmCode = 0;
        assert(route(c, A::RawVrm).boundary == MenuBoundary::Unsupported);
        c.vrmCode = 0x14;
        assert(route(c, A::RawVrm).detail == "dedicated VRM branch");
        c.nvl = true;
        assert(route(c, A::RawVrm).detail == "NVL branch");
        assert(route(c, A::VermeerPm).availability == MenuAvailability::Unattached);
        assert(route(c, A::VermeerPm, true).boundary == MenuBoundary::Unresolved);
    }
}
void family() {
    for (const auto ed : {MenuEdition::LinuxElf, MenuEdition::WindowsPe}) {
        auto c = board(ed, 0x8086, "ROG MAXIMUS Z790 HERO");
        const bool pe = ed == MenuEdition::WindowsPe;
        for (bool gnr : {false, true}) for (bool arl : {false, true}) for (bool nvl : {false, true}) {
            c.gnr = gnr; c.arl = arl; c.nvl = nvl;
            const auto ctl = route(c, A::IntelControls);
            panels(ctl, {nvl ? "intel_ctl6" : gnr ? "intel_ctl5" : arl ? "intel_ctl3" : "intel_ctl"});
            assert(ctl.boundary == (pe ? MenuBoundary::WindowsShown : MenuBoundary::Constructor));
            const auto time = route(c, A::MemoryTimings);
            if (nvl || arl || gnr) panels(time, {nvl ? "nvl_memtime" : arl ? "arl_memtime" : "gnr_memtime"});
            else assert(time.boundary == MenuBoundary::Unsupported);
        }
        c.nvl = c.gnr = false;
        c.arl = true;
        c.vrmCode = 0x13;
        auto z = route(c, A::IntelZBoard);
        if (pe) panels(z, {"arl_mb","am5_vrm_module","arl_tuners"}); else panels(z, {"arl_mb"});
        c.vrmCode = {};
        z = route(c, A::IntelZBoard);
        panels(z, {"arl_mb"});
        assert(z.boundary == (pe ? MenuBoundary::MissingObservation : MenuBoundary::WindowsShown));
        c.nvl = true;
        c.baseboard.value.product = "ROG VZEDC";
        panels(route(c, A::IntelZBoard), {"nvl_mb2"});
        c.baseboard.value.product = "ROG vzedc";
        c.vrmCode = 0x17;
        z = route(c, A::IntelZBoard);
        if (pe) panels(z, {"nvl_mb3"}); else panels(z, {"nvl_mb", "nvl_tuners"});
        c.nvl = c.arl = false;
        for (unsigned dev : {0x4647u, 0x4648u, 0x4660u, 0x4668u, 0xa6ffu, 0xa700u, 0xa780u, 0xa781u}) {
            c.pciDevice = static_cast<std::uint16_t>(dev);
            const bool adl = dev == 0x4648 || dev == 0x4660 || dev == 0x4668 || dev == 0xa700 || dev == 0xa780;
            for (bool rkl : {false, true}) {
                c.rkl = rkl;
                const auto times = route(c, A::MemoryTimings);
                if (adl) panels(times, {"intel_memtime", "adl_timings"});
                else if (rkl) panels(times, {"intel_memtime"});
                else assert(times.boundary == MenuBoundary::Unsupported);
            }
            for (int count : {-1, 24, 25}) for (bool hedt : {false, true}) {
                c.coreCount = count; c.hedtFound = hedt;
                panels(route(c, A::IntelControls), {((count > 24 && !adl) || hedt) ? "intel_ctl2" : "intel_ctl"});
            }
        }
    }
}

Json parse(const std::string &s) { return capture_json::Parser(s).parse(); }
BoardPanelResult decode(const Json &input, const char *action, unsigned vendor = 0x8086,
                        const std::map<std::string, std::string> *edits = nullptr) {
    BoardPanelResult r;
    r.board = "global"; r.action = action; r.pciVendor = static_cast<std::uint16_t>(vendor);
    decodeR7GlobalRoute(input, r, edits);
    ++captureCases;
    return r;
}
const BoardPanelField *find(const BoardPanelResult &r, const std::string &name) {
    for (const auto &entry : r.fields) if (entry.control == name) return &entry;
    return nullptr;
}
void expect(const BoardPanelResult &r, const char *name, const char *value) {
    const auto *f = find(r, name);
    assert(f && f->display == value);
}
void refuse(const Json &input, const char *action, const std::map<std::string, std::string> *edits = nullptr) {
    try { decode(input, action, 0x8086, edits); } catch (const std::invalid_argument &) { ++rejects; return; }
    assert(false && "expected invalid global menu capture");
}
void captures() {
    const auto initial = parse(R"({"edition":"linux","object_name":"PresetName","selected_action":"actionCPU_Report",
        "smbios_type2":{"product_index":1,"manufacturer_index":2,"strings":["ROG\tZ790","ASUS"]}})");
    auto r = decode(initial, "startup-menu");
    expect(r, "dmi_product", "ROG.Z790");
    expect(r, "auto_connect_receiver", "PresetName");
    expect(r, "window_title", "Work Tool");
    expect(r, "action_count", "87");
    expect(r, "attached_count", "82");
    expect(r, "common_filter_steps", "64");
    expect(r, "remove_step", "1"); expect(r, "hide_step", "2");
    expect(r, "common_enabled", "false");
    expect(r, "owner_after_remove", "menuIntel");
    expect(r, "actionCPU_Report", "Intel > CPU Report");
    assert(find(r, "actionCPU_Report")->raw == "menuIntel");
    auto q = initial;
    q.members["edition"] = parse(R"("windows")");
    q.members["probes"] = parse(R"({"windows_admission_block":false})");
    r = decode(q, "startup-menu");
    expect(r, "action_count", "91"); expect(r, "attached_count", "86"); expect(r, "common_filter_steps", "58");
    expect(r, "owner_after_remove", "menuIntel");
    assert(!find(r, "common_enabled"));
    expect(r, "actionForce_Sensor", "Board Functions > Mount Compass");
    q.members["selected_action"] = parse(R"("actionBIOS_Save")");
    r = decode(q, "startup-menu");
    expect(r, "remove_step", "1"); expect(r, "hide_step", "2");
    q.members.at("probes").members["windows_admission_block"] = parse("true");
    r = decode(q, "startup-menu");
    expect(r, "common_filter_steps", "0"); expect(r, "common_visibility", "not reached");
    assert(!find(r, "hide_step"));
    q = parse(R"({"edition":"linux","selected_action":"actionW790_MB","invocation":"slot","probes":{"gnr":true}})");
    r = decode(q, "menu-route");
    expect(r, "admission", "unobserved"); expect(r, "normal_menu", "unobserved"); expect(r, "window_1", "w890_mb");
    q.members["invocation"] = parse(R"("menu")");
    r = decode(q, "menu-route");
    expect(r, "slot_boundary", "missing observation"); expect(r, "slot_detail", "baseboard identity"); expect(r, "window_count", "0");
    q.members["smbios_type2"] = parse(R"({"manufacturer_index":0,"product_index":8,"strings":["x"]})");
    r = decode(q, "menu-route");
    expect(r, "dmi_manufacturer", "Not Specified"); expect(r, "dmi_product", "<BAD INDEX>");
    expect(r, "normal_menu", "startup rejected");
    q.members["edition"] = parse(R"("windows")");
    q.members["probes"] = parse(R"({"windows_admission_block":false})");
    r = decode(q, "menu-route");
    expect(r, "dmi_product", "BAD_INDEX");
    q.members.erase("smbios_type2");
    q.members["dmi"] = parse(R"({"manufacturer":"","product":""})");
    r = decode(q, "menu-route");
    expect(r, "identity_source", "captured DMI getters"); expect(r, "dmi_product", ""); expect(r, "admission", "rejected");
    q = initial; q.members["dmi"] = parse(R"({"manufacturer":"ASUS","product":"ROG"})"); refuse(q, "startup-menu");
    q = initial;
    q.members["selected_action"] = parse(R"("actionAuto_Tuner")");
    refuse(q, "startup-menu");
    q = initial; q.members["access"] = parse("1"); refuse(q, "startup-menu");
    q = initial; q.members.at("smbios_type2").members["product_index"] = parse("256"); refuse(q, "startup-menu");
    q = initial; q.members.at("smbios_type2").members["strings"] = parse(R"(["part\u0000tail"])"); refuse(q, "startup-menu");
    q = initial; q.members["edition"] = parse(R"("macos")"); refuse(q, "startup-menu");
    q = initial; q.members["probes"] = parse(R"({"windows_tr5_flag":false})"); refuse(q, "startup-menu");
    q = initial; q.members["probes"] = parse(R"({"linux_tr5_found":1})"); refuse(q, "startup-menu");
    q = initial; q.members["probes"] = parse(R"({"core_count":-2147483649})"); refuse(q, "startup-menu");
    q = initial; q.members["probes"] = parse(R"({"pci_device":65536})"); refuse(q, "startup-menu");
    q = initial; q.members["probes"] = parse(R"({"unrecognized":false})"); refuse(q, "startup-menu");
    const std::map<std::string, std::string> edits{{"actionCPU_Report","1"}};
    refuse(initial, "startup-menu", &edits);
    q = parse(R"({"edition":"linux","selected_action":"actionCPU_Report","invocation":"slot"})"); refuse(q, "menu-route");
    q = parse(R"({"edition":"linux","selected_action":"actionVRM","invocation":"automatic"})"); refuse(q, "menu-route");
}
void admission() {
    for (const auto ed : {MenuEdition::WindowsPe, MenuEdition::LinuxElf, MenuEdition::LinuxElfR8}) {
        auto c = board(ed, 0x8086, "ordinary");
        c.windowsAdmissionNvl = true;
        for (const char *product : {"ROG MANGO", "MANGO OHTANI", "OHTANI", "GNR", "ASus"}) {
            c.baseboard = MenuBaseboard{"",product};
            const auto r = route(c, A::IntelWBoard);
            const bool yes = std::string(product) == "ROG MANGO" || std::string(product) == "OHTANI" ||
                             std::string(product) == "GNR";
            assert(r.admission == (yes ? MenuAdmission::Accepted : MenuAdmission::Rejected));
            assert(r.admissionReads.size() == (std::string(product) == "ASus" ? 2u : 1u));
        }
        for (const char *brand : {"ASUS", "ROG", "STRIX", "rog", ""}) for (unsigned code : {0u,1u}) {
            c.baseboard = MenuBaseboard{brand,"ordinary"}; c.vrmCode = code;
            const auto r = route(c, A::IntelWBoard);
            const bool known = std::string(brand) == "ASUS" || std::string(brand) == "ROG" || std::string(brand) == "STRIX";
            const bool shortcut = ed == MenuEdition::WindowsPe && std::string(brand) == "ASUS";
            assert(r.admission == (known && (code || shortcut) ? MenuAdmission::Accepted : MenuAdmission::Rejected));
            assert(r.admissionReads.size() == (known && !shortcut ? 3u : 2u));
        }
        c.windowsAdmissionBlock = true;
        c.baseboard = MenuBaseboard{"","ASUS"};
        const auto r = route(c, A::IntelWBoard);
        assert(r.admissionReads.size() == (ed == MenuEdition::WindowsPe ? 0u : 1u));
    }
}

// ---------------------------------------------------------------------------
// R8.1 End-to-End Expansion of All 7 board_probes (P1-P7) + Fail-Closed Guards
// ---------------------------------------------------------------------------
void r8BoardProbes() {
    // P1: AMD action on Intel host (even with spoofed linuxStrixHalo=true & WRX90E DMI) -> not_AMD
    {
        auto c = boardR8(0x8086, "Pro WS WRX90E-SAGE SE");
        c.linuxStrixHalo = true;
        const auto fromMenu = route(c, A::AmdBoard, false);
        assert(fromMenu.availability == MenuAvailability::Hidden);
        assert(fromMenu.boundary == MenuBoundary::NotInvoked);
        assert(fromMenu.windows.empty());
        const auto direct = route(c, A::AmdBoard, true);
        assert(direct.boundary == MenuBoundary::Unsupported);
        assert(direct.detail == "Not Supported!");
        assert(direct.windows.empty());
        assert(direct.probeEvents.empty()); // Never reads linux_strix_halo or baseboard
    }

    // P2: AMD + linuxStrixHalo=false -> board_lookup (all 4 post-lookup sub-paths + fail-closed missing flag)
    {
        // Fail-closed: unobserved linux_strix_halo MUST return MissingObservation, NEVER assume false
        auto missing = board(MenuEdition::LinuxElfR8, 0x1022, "ProArt X870E-CREATOR WIFI");
        const auto mr = route(missing, A::AmdBoard);
        assert(mr.boundary == MenuBoundary::MissingObservation);
        assert(mr.detail == "linux_strix_halo");
        assert(mr.windows.empty());
        assert(mr.probeEvents == std::vector<std::string>({"is_strix_halo"}));

        // P2a: WRX90E / TRX50 -> tr5_mb2
        auto c = boardR8(0x1022, "Pro WS WRX90E-SAGE SE");
        c.linuxStrixHalo = false;
        const auto p2a1 = route(c, A::AmdBoard);
        assert(p2a1.boundary == MenuBoundary::WindowsShown);
        panels(p2a1, {"tr5_mb2"});
        assert(p2a1.probeEvents == std::vector<std::string>({"is_strix_halo", "board_lookup"}));

        c.baseboard.value.product = "Pro WS TRX50-SAGE WIFI";
        panels(route(c, A::AmdBoard), {"tr5_mb2"});

        // P2b: non-WRX90E/TRX50 + linuxTr5Found / linuxShimada -> tr5_mb + 2 am5_vrm_module
        c.baseboard.value.product = "ROG STRIX TR5 TEST";
        c.linuxTr5Found = true;
        const auto p2b = route(c, A::AmdBoard);
        panels(p2b, {"tr5_mb", "am5_vrm_module", "am5_vrm_module"});
        assert(p2b.windows[1].title == "TR5 VCore0 Tuners" && p2b.windows[1].member38 == 0x84);
        assert(p2b.windows[2].title == "TR5 VCore1 Tuners" && p2b.windows[2].member38 == 0x90);
        c.linuxTr5Found = false;
        c.linuxShimada = true;
        panels(route(c, A::AmdBoard), {"tr5_mb", "am5_vrm_module", "am5_vrm_module"});

        // P2c: AYW OC -> am5_mb4
        c.linuxShimada = false;
        c.baseboard.value.product = "ROG B850 AYW OC WIFI";
        panels(route(c, A::AmdBoard), {"am5_mb4"});

        // P2d: Default AM5 -> am5_mb3
        c.baseboard.value.product = "ProArt X870E-CREATOR WIFI";
        panels(route(c, A::AmdBoard), {"am5_mb3"});
    }

    // P3: AMD + linuxStrixHalo=true -> gpt_mb preempting WRX90E/TRX50/AYW/TR5/Shimada
    {
        for (const char *name : {"Pro WS WRX90E-SAGE SE", "Pro WS TRX50-SAGE WIFI",
                                 "ROG B850 AYW OC WIFI", "ProArt X870E-CREATOR WIFI"}) {
            MenuRouteCapture c(MenuEdition::LinuxElfR8, 0x1022);
            c.baseboard = MenuBaseboard{"ASUSTeK COMPUTER INC.", name};
            c.vrmCode = 0x18;
            c.linuxStrixHalo = true;
            // Notice linuxTr5Found / linuxShimada intentionally unobserved: gpt_mb preempts before them!
            const auto r = route(c, A::AmdBoard);
            assert(r.boundary == MenuBoundary::WindowsShown);
            panels(r, {"gpt_mb"});
            assert(r.windows[0].title == "GPT MB");
            assert(r.probeEvents == std::vector<std::string>({"is_strix_halo"}));
        }
    }

    // P4: NVL + VZEDC -> nvl_mb2 (short-circuits before MB_SMB probe & checkvrm, even on BusError!)
    {
        MenuRouteCapture c(MenuEdition::LinuxElfR8, 0x8086);
        c.baseboard = MenuBaseboard{"ASUSTeK COMPUTER INC.", "ROG MAXIMUS Z990 VZEDC"};
        c.nvl = true;
        // Intentionally unobserved nvlSmbusProbe20 and vrmCode
        const auto r1 = route(c, A::IntelZBoard);
        assert(r1.boundary == MenuBoundary::WindowsShown);
        panels(r1, {"nvl_mb2"});
        assert(r1.probeEvents.empty());

        c.nvlSmbusProbe20 = SmbusProbeOutcome::BusError;
        const auto r2 = route(c, A::IntelZBoard);
        assert(r2.boundary == MenuBoundary::WindowsShown);
        panels(r2, {"nvl_mb2"});
    }

    // P5: NVL non-VZEDC + valid_address(0x20)=Hit -> nvl_mb3(mode=3) + BusFault & MissingObservation guards
    {
        MenuRouteCapture c(MenuEdition::LinuxElfR8, 0x8086);
        c.baseboard = MenuBaseboard{"ASUSTeK COMPUTER INC.", "ROG MAXIMUS Z990 APEX"};
        c.nvl = true;

        // Absent observation -> MissingObservation (never coerces to Hit or Miss)
        const auto missing = route(c, A::IntelZBoard);
        assert(missing.boundary == MenuBoundary::MissingObservation);
        assert(missing.detail == "nvl_smbus_probe_20");
        assert(missing.windows.empty());

        // BusError -> BusFault (fail closed: 0 windows, NEVER falls through to nvl_mb3(3) or checkvrm!)
        c.nvlSmbusProbe20 = SmbusProbeOutcome::BusError;
        c.vrmCode = 0x17;
        const auto fault = route(c, A::IntelZBoard);
        assert(fault.boundary == MenuBoundary::BusFault);
        assert(fault.windows.empty());
        assert(fault.probeEvents == std::vector<std::string>({"valid_address(0x20)"}));

        // Hit -> nvl_mb3(3), never requires vrmCode!
        c.nvlSmbusProbe20 = SmbusProbeOutcome::Hit;
        c.vrmCode = {};
        const auto hit = route(c, A::IntelZBoard);
        assert(hit.boundary == MenuBoundary::WindowsShown);
        panels(hit, {"nvl_mb3"});
        assert(hit.windows[0].ctorMode == 3);
        assert(hit.windows[0].title == "NVL MB");
        assert(hit.probeEvents == std::vector<std::string>({"valid_address(0x20)"}));
    }

    // P6: NVL non-VZEDC + valid_address(0x20)=Miss + checkvrm()==0x17 -> nvl_mb3(mode=0)
    {
        MenuRouteCapture c(MenuEdition::LinuxElfR8, 0x8086);
        c.baseboard = MenuBaseboard{"ASUSTeK COMPUTER INC.", "ROG MAXIMUS Z990 EXTREME"};
        c.nvl = true;
        c.nvlSmbusProbe20 = SmbusProbeOutcome::Miss;

        // Missing vrm_code -> MissingObservation
        const auto missing = route(c, A::IntelZBoard);
        assert(missing.boundary == MenuBoundary::MissingObservation);
        assert(missing.detail == "vrm_code");
        assert(missing.windows.empty());

        // EC-SMB bus fault in checkvrm -> BusFault
        c.vrmBusFault = true;
        const auto fault = route(c, A::IntelZBoard);
        assert(fault.boundary == MenuBoundary::BusFault);
        assert(fault.windows.empty());
        c.vrmBusFault = false;

        c.vrmCode = 0x17;
        const auto r = route(c, A::IntelZBoard);
        assert(r.boundary == MenuBoundary::WindowsShown);
        panels(r, {"nvl_mb3"});
        assert(r.windows[0].ctorMode == 0);
        assert(r.probeEvents == std::vector<std::string>({"valid_address(0x20)", "checkvrm"}));
    }

    // P7: NVL non-VZEDC + valid_address(0x20)=Miss + checkvrm()!=0x17 (0x16, 0x15, 0) -> nvl_mb + nvl_tuners
    {
        auto c = boardR8(0x8086, "ROG MAXIMUS Z990 HERO");
        c.nvl = true;
        c.nvlSmbusProbe20 = SmbusProbeOutcome::Miss;
        for (std::uint32_t vrm : {0x16u, 0x15u, 0u}) {
            c.vrmCode = vrm;
            const auto r = route(c, A::IntelZBoard);
            assert(r.boundary == MenuBoundary::WindowsShown);
            panels(r, {"nvl_mb", "nvl_tuners"});
            assert(r.probeEvents == std::vector<std::string>({"valid_address(0x20)", "checkvrm"}));
        }
        // Non-NVL fallbacks preserved
        c.nvl = false; c.arl = true;
        panels(route(c, A::IntelZBoard), {"arl_mb"});
        c.arl = false;
        panels(route(c, A::IntelZBoard), {"adl_mb"});
        c.nvl = {};
        assert(route(c, A::IntelZBoard).boundary == MenuBoundary::MissingObservation);
    }
}

// ---------------------------------------------------------------------------
// R8.1 Version Distinction Matrix (Old Linux vs New Linux-R8 vs Windows PE)
// ---------------------------------------------------------------------------
void r8VersionDistinctions() {
    // 1. Force Sensor visibility & target window divergence
    {
        auto oldEd20 = board(MenuEdition::LinuxElf, 0x8086, "ROG MAXIMUS Z790 EDITION 20");
        const auto rOld = route(oldEd20, A::ForceSensor);
        assert(rOld.availability == MenuAvailability::Reachable);
        assert(rOld.boundary == MenuBoundary::WindowsShown);
        panels(rOld, {"PressureChartWidget"});
        assert(rOld.windows[0].title == "Mounting Pressure");

        auto newEd20 = boardR8(0x8086, "ROG MAXIMUS Z790 EDITION 20");
        assert(route(newEd20, A::ForceSensor).availability == MenuAvailability::Hidden);

        auto oldZ990 = board(MenuEdition::LinuxElf, 0x8086, "ROG MAXIMUS Z990 APEX");
        assert(route(oldZ990, A::ForceSensor).availability == MenuAvailability::Hidden);

        for (const char *name : {"ROG MAXIMUS Z990 APEX", "ROG MAXIMUS Z990 EXTREME"}) {
            auto newZ990 = boardR8(0x8086, name);
            const auto rNew = route(newZ990, A::ForceSensor);
            assert(rNew.availability == MenuAvailability::Reachable);
            assert(rNew.boundary == MenuBoundary::WindowsShown);
            panels(rNew, {"NVLPressureChartWidget"});
            assert(rNew.windows[0].title == "Mount Compass");
        }
        for (const char *hiddenName : {"ROG STRIX Z990-E GAMING WIFI", "ROG MAXIMUS Z790 APEX"}) {
            auto h = boardR8(0x8086, hiddenName);
            assert(route(h, A::ForceSensor).availability == MenuAvailability::Hidden);
        }
        auto peFs = board(MenuEdition::WindowsPe, 0x8086, "ROG MAXIMUS Z990 APEX");
        assert(route(peFs, A::ForceSensor, true).boundary == MenuBoundary::Unresolved);
    }

    // 2. OCTVB: LinuxElfR8 hoists GLOBAL_IS_NVL before octvb_support()
    {
        auto oldNvl = board(MenuEdition::LinuxElf, 0x8086, "ROG MAXIMUS Z990 APEX");
        oldNvl.nvl = true;
        oldNvl.octvbSupport = false;
        const auto rOld = route(oldNvl, A::Octvb);
        assert(rOld.boundary == MenuBoundary::Unsupported);
        assert(rOld.detail == "OCTVB Not Supported!");

        MenuRouteCapture newNvl = boardR8(0x8086, "ROG MAXIMUS Z990 APEX");
        newNvl.nvl = true;
        newNvl.octvbSupport = false;
        const auto rNew = route(newNvl, A::Octvb);
        assert(rNew.boundary == MenuBoundary::WindowsShown);
        panels(rNew, {"octvb5"});
        assert(rNew.probeEvents == std::vector<std::string>({"nvl"}));

        // Even with unobserved octvbSupport, NVL in LinuxElfR8 still opens octvb5!
        newNvl.octvbSupport = {};
        panels(route(newNvl, A::Octvb), {"octvb5"});

        // Non-NVL OCTVB paths (both LinuxElf & LinuxElfR8)
        for (const auto ed : {MenuEdition::LinuxElf, MenuEdition::LinuxElfR8}) {
            auto c = board(ed, 0x8086, "ROG MAXIMUS Z790 HERO");
            c.octvbSupport = false;
            assert(route(c, A::Octvb).boundary == MenuBoundary::Unsupported);
            c.octvbSupport = true;
            c.arl = true; panels(route(c, A::Octvb), {"octvb4"});
            c.arl = false; c.pciDevice = 0xa700; panels(route(c, A::Octvb), {"octvb3"});
            c.pciDevice = 0; c.rkl = true; panels(route(c, A::Octvb), {"octvb3"});
            c.rkl = false; panels(route(c, A::Octvb), {"octvb"});
        }
        // Hidden on AMD
        auto amdOctvb = boardR8(0x1022, "ProArt X870E-CREATOR WIFI");
        assert(route(amdOctvb, A::Octvb).availability == MenuAvailability::Hidden);
    }

    // 3. VF Points (0x90bb50): identical across LinuxElf & LinuxElfR8
    {
        for (const auto ed : {MenuEdition::LinuxElf, MenuEdition::LinuxElfR8}) {
            auto c = board(ed, 0x8086, "ROG MAXIMUS Z990 APEX");
            c.nvl = true; c.ocLock = true; c.ocEnable = true; c.vfptRingPresent = true;
            const auto locked = route(c, A::VfPoints);
            assert(locked.boundary == MenuBoundary::DialogRejected);
            assert(locked.detail == "OC Lock! ");
            assert(locked.windows.empty());

            c.ocLock = true; c.ocEnable = false;
            const auto both = route(c, A::VfPoints);
            assert(both.boundary == MenuBoundary::DialogRejected);
            assert(both.detail == "OC Lock! OC Dis! ");

            c.ocLock = false; c.ocEnable = true; c.vfptRingPresent = true;
            const auto okRing = route(c, A::VfPoints);
            assert(okRing.boundary == MenuBoundary::WindowsShown);
            panels(okRing, {"vf_points_nvl", "vfpoints_ring"});
            assert(okRing.windows[1].ctorMode == 1);

            c.vfptRingPresent = false;
            panels(route(c, A::VfPoints), {"vf_points_nvl"});

            // Non-NVL
            c.nvl = false; c.arl = true; c.vfptPresent = true; c.vfptRingPresent = true;
            const auto arlVf = route(c, A::VfPoints);
            panels(arlVf, {"vf_points_arl", "vfpoints_ring"});
            assert(arlVf.windows[1].ctorMode == 0);

            c.arl = false;
            panels(route(c, A::VfPoints), {"vfpoints", "vfpoints_ring"});

            c.vfptPresent = false; c.vfptRingPresent = false;
            const auto emptyVf = route(c, A::VfPoints);
            assert(emptyVf.boundary == MenuBoundary::WindowsShown);
            assert(emptyVf.windows.empty());
        }
        // Hidden on AMD
        assert(route(boardR8(0x1022, "ProArt X870E-CREATOR WIFI"), A::VfPoints).availability == MenuAvailability::Hidden);
    }

    // 4. V Clamp (0x90e780): exact nested CROSS / MAXIMUS&&ADL / CIDER / is_tr5_es rules
    {
        for (const auto ed : {MenuEdition::LinuxElf, MenuEdition::LinuxElfR8}) {
            auto c = board(ed, 0x8086, "ROG STRIX Z890-E");
            c.arl = true;
            panels(route(c, A::VClamp), {"v_clamp3"});

            c.arl = false;
            // Nested CROSS cases
            for (const char *okCross : {"ROG CROSSHAIR IX HERO", "ROG CROSSHAIR VIII EXTREME", "ROG CROSSHAIR X670E HERO"}) {
                c.pciVendor = 0x1022;
                c.baseboard.value.product = okCross;
                const auto r = route(c, A::VClamp);
                assert(r.availability == MenuAvailability::Reachable);
                panels(r, {"v_clamp2"});
            }
            // Negative nested guards: X670 without CROSS, VIII without EXTREME
            for (const char *bad : {"ProArt X670E-CREATOR WIFI", "ROG CROSSHAIR VIII HERO", "ProArt X870E-CREATOR WIFI"}) {
                c.pciVendor = 0x1022;
                c.baseboard.value.product = bad;
                c.linuxTr5Found = false;
                const auto r = route(c, A::VClamp);
                assert(r.boundary == MenuBoundary::Unsupported);
                assert(r.detail == "Not Supported!");
            }
            // MAXIMUS + ADL -> v_clamp2; MAXIMUS + non-ADL -> Unsupported
            c.pciVendor = 0x8086;
            c.baseboard.value.product = "ROG MAXIMUS Z790 APEX";
            c.pciDevice = 0xa700;
            panels(route(c, A::VClamp), {"v_clamp2"});
            c.pciDevice = 0;
            assert(route(c, A::VClamp).boundary == MenuBoundary::Unsupported);

            // CIDER bypass -> v_clamp2 even with unobserved linuxTr5Found
            c.baseboard.value.product = "ASUS CIDER PRO";
            c.linuxTr5Found = {};
            panels(route(c, A::VClamp), {"v_clamp2"});

            // TR5 ES fallback -> v_clamp2
            c.baseboard.value.product = "Pro WS WRX90E-SAGE SE";
            c.pciVendor = 0x1022;
            c.linuxTr5Found = true;
            panels(route(c, A::VClamp), {"v_clamp2"});
        }
    }

    // 5. actionStress_Mem: attached & Reachable on BOTH AMD and Intel across all 3 editions, permanently UnconnectedNoOp
    {
        for (const auto ed : {MenuEdition::LinuxElf, MenuEdition::LinuxElfR8, MenuEdition::WindowsPe}) {
            for (const std::uint16_t vendor : {std::uint16_t(0x1022), std::uint16_t(0x8086)}) {
                auto c = board(ed, vendor, "ROG MAXIMUS Z790 HERO");
                const auto r = route(c, A::StressMem);
                assert(r.availability == MenuAvailability::Reachable);
                assert(r.boundary == MenuBoundary::UnconnectedNoOp);
                assert(r.windows.empty());
                assert(r.probeEvents.empty());
            }
        }
    }

    // 6. decodeMenuBaseboard bad Type-2 index: "<BAD INDEX>" on both Linux & LinuxR8 vs "BAD_INDEX" on Windows
    {
        const auto bOld = decodeMenuBaseboard(MenuEdition::LinuxElf, 0, 5, {"a"});
        const auto bNew = decodeMenuBaseboard(MenuEdition::LinuxElfR8, 0, 5, {"a"});
        const auto bWin = decodeMenuBaseboard(MenuEdition::WindowsPe, 0, 5, {"a"});
        assert(bOld.product == "<BAD INDEX>" && bNew.product == "<BAD INDEX>" && bWin.product == "BAD_INDEX");
    }
}

// ---------------------------------------------------------------------------
// R8.1 Six-Board (+ Strix Halo & NVL Z990) Cross-Misrouting Regression Gate
// ---------------------------------------------------------------------------
void r8SixBoardCrossMisrouting() {
    // 1. WRX90E
    {
        auto c = boardR8(0x1022, "Pro WS WRX90E-SAGE SE");
        c.linuxStrixHalo = false; c.linuxTr5Found = true; c.vrmCode = 0x14;
        panels(route(c, A::AmdBoard), {"tr5_mb2"});
        const auto vrm = route(c, A::RawVrm);
        panels(vrm, {"vrmread_free_ecram"});
        assert(vrm.railLabels == std::vector<std::string>({"VCore0", "SOC", "VCore1", "VDDIO", "VDD11"}));
        assert(route(c, A::ForceSensor).availability == MenuAvailability::Hidden);
        assert(route(c, A::IntelWBoard).availability == MenuAvailability::Hidden);
        assert(route(c, A::IntelWBoard, true).boundary == MenuBoundary::Unsupported);
        assert(route(c, A::IntelControls, true).boundary == MenuBoundary::Unsupported);
        assert(route(c, A::IntelZBoard).availability == MenuAvailability::Hidden);
    }

    // 2. TRX50
    {
        auto c = boardR8(0x1022, "Pro WS TRX50-SAGE WIFI");
        c.linuxStrixHalo = false; c.linuxTr5Found = false; c.linuxShimada = false;
        c.vrmCode = 0x14; c.ecsmbAm5Any = true;
        panels(route(c, A::AmdBoard), {"tr5_mb2"});
        panels(route(c, A::RawVrm), {"vrmread_am5"});
        assert(route(c, A::ForceSensor).availability == MenuAvailability::Hidden);
        assert(route(c, A::IntelWBoard, true).boundary == MenuBoundary::Unsupported);
        // Flipping Strix Halo on deterministically preempts tr5_mb2 -> gpt_mb
        c.linuxStrixHalo = true;
        panels(route(c, A::AmdBoard), {"gpt_mb"});
    }

    // 3. X870E
    {
        auto c = boardR8(0x1022, "ProArt X870E-CREATOR WIFI");
        c.linuxStrixHalo = false; c.linuxTr5Found = false; c.linuxShimada = false; c.vrmCode = 0x15;
        panels(route(c, A::AmdBoard), {"am5_mb3"});
        const auto vrm = route(c, A::RawVrm);
        panels(vrm, {"vrmread_free_ecram"});
        assert(vrm.railLabels == std::vector<std::string>({"VCore", "SOC", "VDDIO", "VMisc"}));
        assert(route(c, A::ForceSensor).availability == MenuAvailability::Hidden);
        assert(route(c, A::VClamp).boundary == MenuBoundary::Unsupported);
        assert(route(c, A::IntelControls, true).boundary == MenuBoundary::Unsupported);
    }

    // 4. W790
    {
        auto c = boardR8(0x8086, "Pro WS W790E-SAGE SE");
        c.gnr = false; c.hedtFound = true; c.vrmCode = 0x10; c.ecsmbBe = true; c.ecsmbBc = true;
        panels(route(c, A::IntelWBoard), {"w790_mb", "w790_vrm_module"});
        panels(route(c, A::IntelControls), {"intel_ctl2"});
        const auto vrm = route(c, A::RawVrm);
        panels(vrm, {"vrmread_free"});
        assert(vrm.railLabels == std::vector<std::string>({"VCore_1.8V", "FIVRA_1.8V", "FAON_1.0v", "EHV_1.8v", "MC_VCCD"}));
        assert(route(c, A::ForceSensor).availability == MenuAvailability::Hidden);
        assert(route(c, A::AmdBoard).availability == MenuAvailability::Hidden);
        assert(route(c, A::AmdBoard, true).boundary == MenuBoundary::Unsupported);
    }

    // 5. W890
    {
        auto c = boardR8(0x8086, "Pro WS W890E-SAGE SE");
        c.gnr = true; c.vrmCode = 0x14; c.ecsmbB4 = true;
        panels(route(c, A::IntelWBoard), {"w890_mb", "w890_vrm_module"});
        panels(route(c, A::IntelControls), {"intel_ctl5"});
        const auto vrm = route(c, A::RawVrm);
        panels(vrm, {"vrmread_free"});
        assert(vrm.railLabels.size() == 6u && vrm.railLabels[0] == "VCore_1.8V" && vrm.railLabels[5] == "MC_VCCD1");
        assert(route(c, A::ForceSensor).availability == MenuAvailability::Hidden);
        assert(route(c, A::AmdBoard, true).boundary == MenuBoundary::Unsupported);
    }

    // 6. Z790
    {
        auto c = boardR8(0x8086, "ROG MAXIMUS Z790 APEX");
        c.pciDevice = 0xa700; c.vrmCode = 0x15; c.coreCount = 24;
        panels(route(c, A::IntelZBoard), {"adl_mb"});
        panels(route(c, A::IntelControls), {"intel_ctl"});
        panels(route(c, A::Octvb), {"octvb3"});
        panels(route(c, A::VClamp), {"v_clamp2"});
        assert(route(c, A::ForceSensor).availability == MenuAvailability::Hidden);
        assert(route(c, A::AmdBoard, true).boundary == MenuBoundary::Unsupported);
    }

    // 7. Strix Halo
    {
        auto c = boardR8(0x1022, "Pro WS STRIX HALO WORKSTATION");
        c.linuxStrixHalo = true; c.vrmCode = 0x18;
        panels(route(c, A::AmdBoard), {"gpt_mb"});
        const auto vrm = route(c, A::RawVrm);
        panels(vrm, {"vrmread_free"});
        assert(vrm.railLabels == std::vector<std::string>(
            {"VCore", "VCCD", "VSOC", "VDDIO A", "VDDIO B", "MEMVDD A", "MEMVDD B"}));
        // Without "Pro WS", checkvrm() yields 0 -> VRM Unsupported, while AM5_MB_2 still opens gpt_mb!
        c.baseboard.value.product = "ROG STRIX HALO";
        c.vrmCode = 0;
        assert(route(c, A::RawVrm).boundary == MenuBoundary::Unsupported);
        panels(route(c, A::AmdBoard), {"gpt_mb"});
        // With strix_halo=false and vrmCode=0x18, VRM must NOT open Strix Halo 7 rails
        c.linuxStrixHalo = false; c.vrmCode = 0x18;
        assert(route(c, A::RawVrm).railLabels.size() != 7u);
    }

    // 8. NVL / Z990 APEX
    {
        auto c = boardR8(0x8086, "ROG MAXIMUS Z990 APEX");
        c.nvl = true; c.octvbSupport = false; c.nvlSmbusProbe20 = SmbusProbeOutcome::Hit;
        const auto fs = route(c, A::ForceSensor);
        assert(fs.availability == MenuAvailability::Reachable);
        panels(fs, {"NVLPressureChartWidget"});
        panels(route(c, A::Octvb), {"octvb5"});
        const auto z = route(c, A::IntelZBoard);
        panels(z, {"nvl_mb3"}); assert(z.windows[0].ctorMode == 3);
        const auto vrmHit = route(c, A::RawVrm);
        panels(vrmHit, {"vrmread_free"}); assert(vrmHit.windows[0].ctorMode == 3);
        const auto ctl = route(c, A::IntelControls);
        panels(ctl, {"intel_ctl6"});
        assert(ctl.boundary == MenuBoundary::Constructor);
        // BusError fails closed on BOTH ADL_MB and Raw VRM!
        c.nvlSmbusProbe20 = SmbusProbeOutcome::BusError;
        assert(route(c, A::IntelZBoard).boundary == MenuBoundary::BusFault);
        assert(route(c, A::RawVrm).boundary == MenuBoundary::BusFault);
    }
}

void r8CapturesAndRejects() {
    // startup-menu on linux-r8 inspecting actionForce_Sensor
    auto s = parse(R"({"edition":"linux-r8","selected_action":"actionForce_Sensor",
        "dmi":{"manufacturer":"ASUSTeK COMPUTER INC.","product":"ROG MAXIMUS Z990 APEX"}})");
    auto r = decode(s, "startup-menu", 0x8086);
    expect(r, "edition", "Linux ELF (R8)");
    expect(r, "action_count", "87");
    expect(r, "attached_count", "82");
    expect(r, "menu_caption", "Force Sensor");
    expect(r, "normal_menu", "reachable");

    s.members["dmi"] = parse(R"({"manufacturer":"ASUSTeK COMPUTER INC.","product":"ROG MAXIMUS Z790 EDITION 20"})");
    r = decode(s, "startup-menu", 0x8086);
    expect(r, "normal_menu", "hidden");

    // menu-route: Strix Halo -> gpt_mb
    auto m = parse(R"({"edition":"linux-r8","selected_action":"actionAM5_MB_2","invocation":"menu",
        "dmi":{"manufacturer":"ASUSTeK COMPUTER INC.","product":"Pro WS WRX90E-SAGE SE"},
        "probes":{"linux_strix_halo":true,"vrm_code":24}})");
    r = decode(m, "menu-route", 0x1022);
    expect(r, "edition", "Linux ELF (R8)");
    expect(r, "slot_rva", "0x90f8a0");
    expect(r, "window_1", "gpt_mb");
    expect(r, "window_1_title", "GPT MB");
    assert(!find(r, "window_1_selector"));
    expect(r, "probe_events", "is_strix_halo");

    // menu-route: NVL SMBus 0x20 Hit -> nvl_mb3 mode 3
    m = parse(R"({"edition":"linux-r8","selected_action":"actionADL_MB","invocation":"menu",
        "dmi":{"manufacturer":"ASUSTeK COMPUTER INC.","product":"ROG MAXIMUS Z990 APEX"},
        "probes":{"nvl":true,"nvl_smbus_probe_20":"hit"}})");
    r = decode(m, "menu-route", 0x8086);
    expect(r, "slot_rva", "0x907070");
    expect(r, "window_1", "nvl_mb3");
    expect(r, "window_1_mode", "3");
    expect(r, "probe_events", "valid_address(0x20)");

    // menu-route: NVL SMBus 0x20 BusError -> bus fault (0 windows)
    m.members.at("probes").members["nvl_smbus_probe_20"] = parse(R"("bus_error")");
    r = decode(m, "menu-route", 0x8086);
    expect(r, "slot_boundary", "bus fault");
    expect(r, "window_count", "0");

    // menu-route: NVL SMBus 0x20 Miss + vrm_code 0x17 -> nvl_mb3 mode 0
    m.members.at("probes").members["nvl_smbus_probe_20"] = parse(R"("miss")");
    m.members.at("probes").members["vrm_code"] = parse("23");
    r = decode(m, "menu-route", 0x8086);
    expect(r, "window_1", "nvl_mb3");
    expect(r, "window_1_mode", "0");
    expect(r, "probe_events", "valid_address(0x20), checkvrm");

    // menu-route: actionStress_Mem -> unconnected no-op
    m = parse(R"({"edition":"linux-r8","selected_action":"actionStress_Mem","invocation":"menu",
        "dmi":{"manufacturer":"ASUSTeK COMPUTER INC.","product":"ROG MAXIMUS Z790 HERO"}})");
    r = decode(m, "menu-route", 0x8086);
    expect(r, "method_index", "none");
    expect(r, "slot_rva", "none");
    expect(r, "normal_menu", "reachable");
    expect(r, "slot_boundary", "unconnected no-op");
    expect(r, "window_count", "0");

    // menu-route: actionOCTVB NVL bypasses octvb_support
    m = parse(R"({"edition":"linux-r8","selected_action":"actionOCTVB","invocation":"menu",
        "dmi":{"manufacturer":"ASUSTeK COMPUTER INC.","product":"ROG MAXIMUS Z990 APEX"},
        "probes":{"nvl":true,"octvb_support":false}})");
    r = decode(m, "menu-route", 0x8086);
    expect(r, "slot_rva", "0x90c920");
    expect(r, "window_1", "octvb5");

    // Edition-mismatch rejections & malformed probe rejections
    auto bad = parse(R"({"edition":"linux","selected_action":"actionAM5_MB_2","invocation":"slot",
        "probes":{"linux_strix_halo":true}})");
    refuse(bad, "menu-route");
    bad = parse(R"({"edition":"windows","selected_action":"actionADL_MB","invocation":"slot",
        "probes":{"nvl_smbus_probe_20":"hit"}})");
    refuse(bad, "menu-route");
    bad = parse(R"({"edition":"linux","selected_action":"actionADL_MB","invocation":"slot",
        "probes":{"nvl_smbus_probe_20":"miss"}})");
    refuse(bad, "menu-route");
    bad = parse(R"({"edition":"linux-r8","selected_action":"actionADL_MB","invocation":"slot",
        "probes":{"nvl_smbus_probe_20":"maybe"}})");
    refuse(bad, "menu-route");
    bad = parse(R"({"edition":"linux-r8","selected_action":"actionVRM","invocation":"slot",
        "probes":{"raw_vrm_smbus_addr":32}})");
    refuse(bad, "menu-route");
    bad = parse(R"({"edition":"linux-r8","selected_action":"actionVRM","invocation":"menu",
        "dmi":{"manufacturer":"ASUSTeK COMPUTER INC.","product":"Pro WS STRIX HALO"},
        "probes":{"nvl":false,"vrm_code":24,"linux_strix_halo":true}})");
    const std::map<std::string, std::string> writeAttempt{{"VCore", "1200"}};
    refuse(bad, "menu-route", &writeAttempt);
}
}
int main() {
    boards();
    family();
    captures();
    admission();
    r8BoardProbes();
    r8VersionDistinctions();
    r8SixBoardCrossMisrouting();
    r8CapturesAndRejects();
    std::cout << typedCases << " typed routes, " << captureCases << " decoded menu captures, "
              << rejects << " rejected captures\n";
}
