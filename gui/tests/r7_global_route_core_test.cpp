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
    for (const auto ed : {MenuEdition::WindowsPe, MenuEdition::LinuxElf}) {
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
}
int main() {
    boards();
    family();
    captures();
    admission();
    std::cout << typedCases << " typed routes, " << captureCases << " decoded menu captures, "
              << rejects << " rejected captures\n";
}
