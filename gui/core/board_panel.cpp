// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_panel_registry.h"
#include "board_tr5.h"
#include "bounded_json.h"
#include "r4_w790_a.h"
#include "r4_w790_b.h"
#include "r4_w890_b.h"
#include "r4_wrx90_a.h"
#include "r4_wrx90_b.h"
#include "r5_w790_a.h"
#include "r5_w790_b.h"
#include "r5_w890_a.h"
#include "r5_w890_b.h"
#include "r5_wrx90_b.h"
#include "r5_trx50_a.h"
#include "r5_z790_b.h"
#include "r6_wrx90_a.h"
#include "r6_wrx90_b.h"
#include "r6_w790_a.h"
#include "r6_w790_b.h"
#include "r6_w890_a.h"
#include "r6_w890_b.h"
#include "r6_trx50_a.h"
#include "r6_trx50_b.h"
#include "r6_z790_b.h"
#include "r7_wrx90_a.h"
#include "r7_wrx90_b.h"
#include "r7_wrx90_c.h"
#include "r7_wrx90_d.h"
#include "r7_w790_a.h"
#include "r7_w790_b.h"
#include "r7_w790_c.h"
#include "r7_w790_d.h"
#include "r7_w790_platform.h"
#include "r7_w890_a.h"
#include "r7_w890_b.h"
#include "r7_w890_c.h"
#include "r7_w890_d.h"
#include "r7_trx50_a.h"
#include "r7_trx50_b.h"
#include "r7_trx50_c.h"
#include "r7_trx50_d.h"
#include "r7_z790_a.h"
#include "r7_z790_b.h"
#include "r7_z790_c.h"
#include "r7_z790_d.h"
#include "r7_x870e_a.h"
#include "r7_global_host.h"
#include "r7_global_bus.h"
#include "r7_global_route.h"
#include "r7_global_profiles.h"
#include "r8_route_actions.h"
#include "r8_bus_vrm.h"
#include "r8_new_panels.h"
#include "r8_unported_panels.h"
#include "r8_intel_gaps.h"
#include "r8_amd_gaps.h"
#include "r84_s01_rw_debug.h"
#include "r84_s02a_board_vrm.h"
#include "r84_s02b_board_eng.h"
#include "r84_s03_amd_oc.h"
#include "r84_s04a_intel_ctl.h"
#include "r84_s04b_xoc_pm_tools.h"
#include "r84_s05_octvb_vf.h"
#include "r84_s06_ddr5_mem.h"
#include "r84_s07_ui_util.h"
#include "r84_s08_s09_db_bt.h"
#include "r84_s10_i3c.h"
#include "tr5_first_apply.h"
#include "tr5_loadline.h"
#include <cerrno>

namespace octool { namespace core {
namespace {
using RegistryFn = PanelActionTable (*)();

PanelActionTable r8BusVrmActionsByValue() { return r8BusVrmActions(); }

const RegistryFn *r8RegistryTable(std::size_t &count) {
    static const RegistryFn registries[] = {
        r8RouteActions,
        r8BusVrmActionsByValue,
        r8NewPanelsActions,
        r8UnportedActions,
        r8IntelGapsActions,
        r8AmdGapsActions,
        r84S01Actions,
        r84S02aActions,
        r84S02bActions,
        r84S03Actions,
        r84S04aActions,
        r84S04bActions,
        r84S05Actions,
        r84S06Actions,
        r84S07Actions,
        r84S08Actions,
        r84S09Actions,
        r84S10Actions
    };
    count = sizeof(registries) / sizeof(registries[0]);
    return registries;
}

const PanelAction *findR8PanelAction(const std::string &board, const std::string &name) {
    std::size_t count = 0;
    const RegistryFn *registries = r8RegistryTable(count);
    for (std::size_t i = 0; i < count; ++i) {
        if (const auto *hit = findPanelActionInTable(registries[i](), board, name)) return hit;
    }
    return nullptr;
}

PanelActionTable legacyPanelActionTable() {
    static const PanelAction actions[] = {
        {"w790", "vrm-second-apply", true, decodeW790SecondApply},
        {"w790", "vrm-loadline-apply", true, decodeR6W790A},
        {"w790", "vrm-loadline-refresh", false, decodeR6W790A},
        {"w790", "mc-vccd-apply", true, decodeR6W790B},
        {"w790", "mc-vccd-refresh", false, decodeR6W790B},
        {"w890", "vrm-mc-apply", true, decodeR5W890A},
        {"w890", "vrm-vmin-apply", true, decodeR5W890B},
        {"w890", "board-ocp-apply", true, decodeR5W890B},
        {"w890", "board-ocp-refresh", false, decodeR5W890B},
        {"w890", "board-vcore2-refresh", false, decodeR6W890A},
        {"w890", "vrm-rail-apply", true, decodeR6W890B},
        {"wrx90e", "mb2-apply-bclk", true, decodeR5Wrx90B},
        {"trx50", "mb2-apply-bclk", true, decodeR5Wrx90B},
        {"wrx90e", "paged-loadline-apply", true, decodeR6Trx50A},
        {"trx50", "paged-loadline-apply", true, decodeR6Trx50A},
        {"tr5", "manual-bclk-apply", true, decodeTr5ManualClock},
        {"tr5", "manual-bclk-refresh", false, decodeTr5ManualClock},
        {"tr5", "fallback-vrm-apply", true, decodeR6Trx50B},
        {"tr5", "fallback-power-refresh", false, decodeR6Trx50A},
        {"z790", "tvb-write", true, decodeR5Z790B},
        {"z790", "tvb-report", false, decodeR5Z790B},
        {"z790", "ocmb-ratio-write", true, decodeR6Z790B},
        {"z790", "ocmb-ratio-read", false, decodeR6Z790B},
        {"wrx90e", "tmc-startup-1405", false, decodeR7Wrx90A},
        {"wrx90e", "tmc-slot5-service-1405", false, decodeR7Wrx90A},
        {"wrx90e", "tmc-slot5-apply-1405", true, decodeR7Wrx90A},
        {"wrx90e", "ecram-bank-view", true, decodeR7Wrx90B},
        {"wrx90e", "mb2-named-refresh", true, decodeR7Wrx90C},
        {"trx50", "mb2-named-refresh", true, decodeR7Wrx90C},
        {"wrx90e", "ecram-viewer-lifecycle", true, decodeR7Wrx90D},
        {"w790", "faon-ehv-voltage-apply", true, decodeR7W790A},
        {"w790", "faon-ehv-voltage-refresh", false, decodeR7W790A},
        {"w790", "vcore-fivra-voltage-apply", true, decodeR7W790B},
        {"w790", "vcore-fivra-voltage-refresh", false, decodeR7W790B},
        {"w790", "vrm-voltage-startup", false, decodeR7W790C},
        {"w790", "mb-bclk-apply", true, decodeR7W790D},
        {"w790", "mb-bclk-refresh", false, decodeR7W790D},
        {"w790", "mb-voltage-apply", true, decodeR7W790Platform},
        {"w890", "board-vcore1-refresh", false, decodeR7W890A},
        {"w890", "vrm-rail-refresh", false, decodeR7W890A},
        {"w890", "board-ec-rails-refresh", false, decodeR7W890B},
        {"w890", "board-loadline-apply", true, decodeR7W890C},
        {"w890", "board-loadline-refresh", false, decodeR7W890C},
        {"w890", "board-voltage-apply", true, decodeR7W890D},
        {"tr5", "fallback-rail-apply", true, decodeR7Trx50A},
        {"tr5", "fallback-rail-refresh", false, decodeR7Trx50A},
        {"tr5", "fallback-first-apply", true, decodeR7Trx50B},
        {"tr5", "fallback-vrm-feedback", true, decodeR7Trx50C},
        {"tr5", "fallback-vrm-refresh", false, decodeR7Trx50C},
        {"trx50", "mb2-named-publication", false, decodeR7Trx50D},
        {"wrx90e", "mb2-named-publication", false, decodeR7Trx50D},
        {"z790", "core-ratio-report", false, decodeR7Z790A},
        {"z790", "core-frequency-report", false, decodeR7Z790A},
        {"z790", "ocmb-ring-atom-read", false, decodeR7Z790B},
        {"z790", "ocmb-ring-atom-apply", true, decodeR7Z790B},
        {"z790", "adl-times-channel-report", false, decodeR7Z790C},
        {"z790", "vf-points-list", false, decodeR7Z790D},
        {"z790", "vf-points-refresh", false, decodeR7Z790D},
        {"x870e", "smu-pm-reply", false, decodeR7X870eA},
        {"x870e", "mp5-cold-calibration", false, decodeR7X870eA},
        {"global", "linux-module-version", false, decodeR7GlobalHost},
        {"global", "linux-token-first-read", false, decodeR7GlobalHost},
        {"global", "linux-port-caps-v1", false, decodeR7GlobalHost},
        {"global", "host-bridge-identity", false, decodeR7GlobalHost},
        {"global", "adl-timing-reads", false, decodeR7GlobalHost},
        {"global", "default-tcc-target", false, decodeR7GlobalHost},
        {"global", "ec-rail-telemetry", false, decodeR7GlobalBus},
        {"global", "smbus-telemetry", false, decodeR7GlobalBus},
        {"global", "startup-menu", false, decodeR7GlobalRoute},
        {"global", "menu-route", false, decodeR7GlobalRoute},
        {"global", "ccx-profile-session", true, decodeR7GlobalProfiles},
        {"global", "board-apply-notice", false, decodeR7GlobalProfiles},
        {"global", "intel-profile-picker", false, decodeR7GlobalProfiles},
        {"global", "intel-xoc-window", false, decodeR7GlobalProfiles}
    };
    return {actions, sizeof(actions) / sizeof(actions[0])};
}

const PanelAction *findPanelAction(const std::string &board, const std::string &name) {
    if (const auto *hit = findPanelActionInTable(legacyPanelActionTable(), board, name)) return hit;
    return findR8PanelAction(board, name);
}

BoardPanelResult decodeCapture(const std::string &json, const std::array<std::string, 2> *loadline,
                               const Tr5FirstEdits *first, const std::map<std::string,std::string> *w790Edits = nullptr,
                               const std::string &w790Action = {},
                               const std::map<std::string, std::string> *panelEdits = nullptr) {
    using namespace capture_json;
    BoardPanelResult result;
    try {
        const auto root = Parser(json, BoardPanelCaptureMaxBytes).parse();
        check(uint(root.at("schema"), 1) == 1, "Unsupported board capture schema");
        const auto &board = root.at("board");
        const auto &action = root.at("action");
        const auto &inputs = root.at("inputs");
        check(board.kind == Json::String && action.kind == Json::String && inputs.kind == Json::Object,
              "Expected board and action names and an inputs object");
        result.board = board.text;
        result.action = action.text;
        const auto *panelAction = findPanelAction(result.board, result.action);
        if (loadline)
            check((result.board == "wrx90e" || result.board == "trx50") &&
                  (result.action == "loadline-refresh" || result.action == "loadline-apply"),
                  "Editing requires a TR5 load-line capture");
        if (first)
            check((result.board == "wrx90e" || result.board == "trx50") && result.action == "first-apply",
                  "Editing the first Apply requires a TR5 first-apply capture");
        if (panelEdits)
            check(panelAction && panelAction->editable, "Panel edits require the corresponding editable capture");
        if (w790Edits) {
            check(result.board == "w790" && (w790Action.empty() || result.action == w790Action),
                  "W790 edits require the corresponding Apply capture");
            std::size_t matched = 0;
            bool editable = false;
            for (const auto &control : w790EditControls()) {
                if (result.action != control.action) continue;
                editable = true;
                matched += w790Edits->count(control.control);
            }
            check(editable && matched == w790Edits->size(),
                  "W790 edits require the corresponding Apply capture");
        }
        result.pciVendor = static_cast<std::uint16_t>(uint(root.at("pci_vendor"), 65535));
        const bool amd = result.pciVendor == 0x1022 || result.pciVendor == 0x1002;
        if (result.board == "w790" || result.board == "w890") {
            const auto &gnr = root.at("gnr_sp");
            check(!amd && gnr.kind == Json::Boolean && (gnr.text == "true") == (result.board == "w890"),
                  "Board disagrees with the original PCI vendor / Granite Rapids selector");
            if (panelAction) panelAction->decode(inputs, result, panelEdits);
            else if (result.board == "w790") {
                if (result.action == "faon-ehv-ocp-apply" || result.action == "faon-ehv-ocp-refresh")
                    result.w790PanelEdits = decodeW790OcpAction(result.action, inputs, result, w790Edits);
                else if (result.action == "rails-apply")
                    result.w790PanelEdits = decodeW790RailsApply(inputs, result, w790Edits);
                else if (result.action == "faon-ehv-combined-apply")
                    result.w790PanelEdits = decodeW790CombinedApply(inputs, result, w790Edits);
                else if (result.action == "vcore-fivra-ocp-apply" || result.action == "vcore-fivra-ocp-refresh")
                    result.w790PanelEdits = decodeW790VcoreFivraOcp(result.action, inputs, result, w790Edits);
                else decodeW790BoardAction(result.action, inputs, result, w790Edits);
            } else if (result.action == "vrm-address-probe") decodeW890AddressProbe(inputs, result);
            else decodeW890BoardAction(result.action, inputs, result);
        } else if (result.board == "global") {
            check(panelAction, "Unknown shared capture action");
            panelAction->decode(inputs, result, panelEdits);
        } else if (result.board == "x870e") {
            const auto &dmi = root.at("dmi_product");
            check(result.pciVendor == 0x1022 && equals(dmi, Json::String, "ProArt X870E-CREATOR WIFI") && panelAction,
                  "Expected an AMD ProArt X870E-CREATOR WIFI capture");
            result.dmiProduct = dmi.text;
            panelAction->decode(inputs, result, panelEdits);
        } else if (result.board == "z790") {
            check(result.pciVendor == 0x8086 && panelAction, "Expected an Intel Z790 panel capture");
            panelAction->decode(inputs, result, panelEdits);
        } else if (result.board == "gpt") {
            check(amd && panelAction, "Expected an AMD Strix Halo (GPT) panel capture");
            panelAction->decode(inputs, result, panelEdits);
        } else if (result.board == "nvl" || result.board == "arl") {
            check(result.pciVendor == 0x8086 && panelAction, "Expected an Intel client panel capture");
            panelAction->decode(inputs, result, panelEdits);
        } else {
            check(result.board == "wrx90e" || result.board == "trx50" || result.board == "tr5", "Unsupported board capture");
            const auto &dmi = root.at("dmi_product");
            check(dmi.kind == Json::String, "Expected DMI product string");
            result.dmiProduct = dmi.text;
            if (result.board == "tr5") {
                check(panelAction, "Expected a registered alternate tr5_mb panel action");
                panelAction->decode(inputs, result, panelEdits);
            } else {
                const auto expected = result.board == "wrx90e" ? Tr5Board::Wrx90e : Tr5Board::Trx50;
                check(matchTr5Board(result.pciVendor, result.dmiProduct) == expected,
                      "Board disagrees with the original PCI vendor / DMI selector");
                if (first) decodeTr5FirstApply(inputs, result, first);
                else if (loadline) decodeTr5LoadlineAction(result.action, inputs, result, loadline);
                else if (result.action == "constructor-probes" || result.action == "clocks-init-refresh")
                    decodeTr5ConstructorProbes(inputs, result);
                else if (panelAction) panelAction->decode(inputs, result, panelEdits);
                else if (result.action == "mb2-bclk-refresh") decodeTr5FchClockRefresh(inputs, result);
                else decodeTr5BoardAction(result.action, inputs, result);
            }
        }
        if (!result.error && inputs.has("tmc_firmware_1405"))
            decodeWrx90TmcFirmware1405(inputs, result);
        if (!result.error && inputs.has("tmc_peripherals_1405"))
            decodeWrx90TmcPeripherals1405(inputs, result);
    } catch (const std::invalid_argument &e) {
        result.error = -EINVAL;
        result.detail = e.what();
    }
    if (result.error) {
        result.fields.clear();
        result.vcore0Input.clear();
        result.vcore1Input.clear();
        result.w790LoadlineEdits.clear();
        result.w790PanelEdits.clear();
        result.w890McRow = -1;
        result.w890McEdits.clear();
        result.panelTextEdits.clear();
        result.firstEdits = {};
        result.firstEnableReadback = -1;
        result.tmcState = {};
    }
    return result;
}
}

const std::vector<W790EditControl> &w790EditControls() {
    static const std::vector<W790EditControl> controls{
        {"faon-ehv-loadline-apply", "lineEdit_20", "FAON LL", "--faon-ll"},
        {"faon-ehv-loadline-apply", "lineEdit_21", "EHV LL", "--ehv-ll"},
        {"faon-ehv-ocp-apply", "lineEdit_22", "FAON OCP", "--faon-ocp"},
        {"faon-ehv-ocp-apply", "lineEdit_23", "EHV OCP", "--ehv-ocp"},
        {"faon-ehv-combined-apply", "lineEdit_20", "FAON LL", "--faon-ll"},
        {"faon-ehv-combined-apply", "lineEdit_21", "EHV LL", "--ehv-ll"},
        {"faon-ehv-combined-apply", "lineEdit_22", "FAON OCP", "--faon-ocp"},
        {"faon-ehv-combined-apply", "lineEdit_23", "EHV OCP", "--ehv-ocp"},
        {"vcore-fivra-ocp-apply", "lineEdit_14", "VCore OCP", "--vcore-ocp"},
        {"vcore-fivra-ocp-apply", "lineEdit_15", "FIVRA OCP", "--fivra-ocp"},
        {"rails-apply", "lineEdit_6", "PCH_V082", "--pch-v082"},
        {"rails-apply", "lineEdit_7", "PCH_V105", "--pch-v105"},
        {"rails-apply", "lineEdit_8", "VNN Main", "--vnn-main"},
    };
    return controls;
}

BoardPanelResult decodeBoardPanelCapture(const std::string &json) { return decodeCapture(json, nullptr, nullptr); }

BoardPanelResult simulateBoardLoadlineEdit(const std::string &json, const std::string &vcore0, const std::string &vcore1) {
    const std::array<std::string, 2> edits{{vcore0, vcore1}};
    return decodeCapture(json, &edits, nullptr);
}

BoardPanelResult simulateBoardFirstEdit(const std::string &json, const Tr5FirstEdits &edits) {
    return decodeCapture(json, nullptr, &edits);
}

BoardPanelResult simulateW790LoadlineEdit(const std::string &json, const std::map<std::string,std::string> &edits) {
    return simulateW790PanelEdit(json, "faon-ehv-loadline-apply", edits);
}

BoardPanelResult simulateW790PanelEdit(const std::string &json, const std::string &action,
                                       const std::map<std::string,std::string> &edits) {
    return decodeCapture(json, nullptr, nullptr, &edits, action);
}

BoardPanelResult simulateBoardPanelEdit(const std::string &json, const std::map<std::string, std::string> &edits) {
    return decodeCapture(json, nullptr, nullptr, nullptr, {}, &edits);
}

std::vector<RegisteredPanelAction> listLegacyPanelActions() {
    std::vector<RegisteredPanelAction> out;
    const PanelActionTable table = legacyPanelActionTable();
    out.reserve(table.count);
    for (std::size_t i = 0; i < table.count; ++i) {
        out.push_back({table.entries[i].board, table.entries[i].name, table.entries[i].editable});
    }
    return out;
}

std::vector<RegisteredPanelAction> listR8PanelActions() {
    std::vector<RegisteredPanelAction> out;
    std::size_t regCount = 0;
    const RegistryFn *registries = r8RegistryTable(regCount);
    for (std::size_t r = 0; r < regCount; ++r) {
        const PanelActionTable table = registries[r]();
        if (!table.entries) continue;
        for (std::size_t i = 0; i < table.count; ++i) {
            out.push_back({table.entries[i].board, table.entries[i].name, table.entries[i].editable});
        }
    }
    return out;
}
} }
