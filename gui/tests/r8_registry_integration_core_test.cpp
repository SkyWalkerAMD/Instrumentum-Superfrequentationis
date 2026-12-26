// SPDX-License-Identifier: GPL-2.0-only
#include "../core/board_panel.h"
#include "../core/board_panel_registry.h"
#include "../core/r8_amd_gaps.h"
#include "../core/r8_bus_vrm.h"
#include "../core/r8_intel_gaps.h"
#include "../core/r8_new_panels.h"
#include "../core/r8_route_actions.h"
#include "../core/r8_unported_panels.h"
#include "../core/r84_s01_rw_debug.h"
#include "../core/r84_s02a_board_vrm.h"
#include "../core/r84_s02b_board_eng.h"
#include "../core/r84_s03_amd_oc.h"
#include "../core/r84_s04a_intel_ctl.h"
#include "../core/r84_s04b_xoc_pm_tools.h"
#include "../core/r84_s05_octvb_vf.h"
#include "../core/r84_s06_ddr5_mem.h"
#include "../core/r84_s07_ui_util.h"
#include "../core/r84_s08_s09_db_bt.h"
#include "../core/r84_s10_i3c.h"
#include <cassert>
#include <cerrno>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;

namespace {

using ValueRegistryFn = PanelActionTable (*)();
using RefRegistryFn = const PanelActionTable &(*)();

std::set<std::pair<std::string, std::string>> hardcodedLegacyActions() {
    return {
        {"w790", "faon-ehv-ocp-apply"},
        {"w790", "faon-ehv-ocp-refresh"},
        {"w790", "rails-apply"},
        {"w790", "faon-ehv-combined-apply"},
        {"w790", "vcore-fivra-ocp-apply"},
        {"w790", "vcore-fivra-ocp-refresh"},
        {"w790", "faon-ehv-loadline-apply"},
        {"w790", "faon-ehv-loadline-refresh"},
        {"w790", "rails-refresh"},
        {"w790", "vcore-fivra-apply"},
        {"w790", "vcore-fivra-refresh"},
        {"w890", "vrm-address-probe"},
        {"wrx90e", "loadline-refresh"},
        {"wrx90e", "loadline-apply"},
        {"wrx90e", "first-apply"},
        {"wrx90e", "constructor-probes"},
        {"wrx90e", "clocks-init-refresh"},
        {"wrx90e", "mb2-bclk-refresh"},
        {"trx50", "loadline-refresh"},
        {"trx50", "loadline-apply"},
        {"trx50", "first-apply"},
        {"trx50", "constructor-probes"},
        {"trx50", "clocks-init-refresh"},
        {"trx50", "mb2-bclk-refresh"},
    };
}

std::set<std::string> validBoards() {
    return {"arl", "global", "gpt", "nvl", "tr5", "trx50",
            "w790", "w890", "wrx90e", "x870e", "z790"};
}

} // namespace

int main() {
    // 1. Compile-time signature verification of all 18 R8 registry entry points.
    const ValueRegistryFn valueRegistries[] = {
        r8RouteActions,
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
        r84S10Actions,
    };
    const RefRegistryFn busVrmRegistry = r8BusVrmActions;

    std::size_t directTotal = 0;
    const PanelActionTable &busVrmTable = busVrmRegistry();
    assert(busVrmTable.entries != nullptr);
    assert(busVrmTable.count == 5);
    directTotal += busVrmTable.count;
    for (std::size_t i = 0; i < busVrmTable.count; ++i) {
        assert(busVrmTable.entries[i].board != nullptr && busVrmTable.entries[i].board[0] != '\0');
        assert(busVrmTable.entries[i].name != nullptr && busVrmTable.entries[i].name[0] != '\0');
        assert(busVrmTable.entries[i].decode != nullptr);
    }

    const std::size_t valueCount = sizeof(valueRegistries) / sizeof(valueRegistries[0]);
    assert(valueCount == 17);
    for (std::size_t r = 0; r < valueCount; ++r) {
        const PanelActionTable table = valueRegistries[r]();
        assert(table.entries != nullptr);
        assert(table.count > 0);
        directTotal += table.count;
        for (std::size_t i = 0; i < table.count; ++i) {
            assert(table.entries[i].board != nullptr && table.entries[i].board[0] != '\0');
            assert(table.entries[i].name != nullptr && table.entries[i].name[0] != '\0');
            assert(table.entries[i].decode != nullptr);
        }
    }
    assert(directTotal == 181);

    // 2. Verify listLegacyPanelActions() and listR8PanelActions() integrity & zero collisions.
    const auto legacy = listLegacyPanelActions();
    const auto r8 = listR8PanelActions();
    assert(legacy.size() >= 71);
    assert(r8.size() == 181);

    std::set<std::pair<std::string, std::string>> legacyKeys = hardcodedLegacyActions();
    for (const auto &entry : legacy) {
        assert(!entry.board.empty());
        assert(!entry.name.empty());
        const auto inserted = legacyKeys.insert(std::make_pair(entry.board, entry.name));
        assert(inserted.second);
    }
    assert(legacyKeys.count(std::make_pair(std::string("w790"), std::string("vrm-second-apply"))) == 1);
    assert(legacyKeys.count(std::make_pair(std::string("global"), std::string("startup-menu"))) == 1);
    assert(legacyKeys.count(std::make_pair(std::string("global"), std::string("menu-route"))) == 1);

    const auto allowedBoards = validBoards();
    std::set<std::pair<std::string, std::string>> r8Keys;
    std::size_t editableCount = 0;
    std::size_t readonlyCount = 0;
    std::string sampleGlobalReadonly;
    std::string sampleGptAction;
    std::string sampleNvlAction;
    std::string sampleArlAction;
    std::string sampleX870eAction;

    for (const auto &entry : r8) {
        assert(!entry.board.empty());
        assert(!entry.name.empty());
        assert(allowedBoards.count(entry.board) == 1);
        const auto key = std::make_pair(entry.board, entry.name);
        assert(r8Keys.insert(key).second);
        assert(legacyKeys.count(key) == 0);
        if (entry.editable) {
            ++editableCount;
        } else {
            ++readonlyCount;
            if (entry.board == "global" && sampleGlobalReadonly.empty()) {
                sampleGlobalReadonly = entry.name;
            }
        }
        if (entry.board == "gpt" && sampleGptAction.empty()) sampleGptAction = entry.name;
        if (entry.board == "nvl" && sampleNvlAction.empty()) sampleNvlAction = entry.name;
        if (entry.board == "arl" && sampleArlAction.empty()) sampleArlAction = entry.name;
        if (entry.board == "x870e" && sampleX870eAction.empty()) sampleX870eAction = entry.name;
    }
    assert(r8Keys.size() == 181);
    assert(editableCount > 0 && readonlyCount > 0 && editableCount + readonlyCount == 181);
    assert(!sampleGlobalReadonly.empty());
    assert(!sampleGptAction.empty());
    assert(!sampleNvlAction.empty());
    assert(!sampleArlAction.empty());
    assert(!sampleX870eAction.empty());

    // 3. Verify board_panel.cpp actually dispatches into R8 handlers (not "Unknown shared capture action").
    {
        const std::string json =
            std::string("{\"schema\":1,\"board\":\"global\",\"action\":\"") +
            sampleGlobalReadonly + "\",\"pci_vendor\":32902,\"inputs\":{}}";
        const auto res = decodeBoardPanelCapture(json);
        assert(res.detail != "Unknown shared capture action");
    }

    // 4. Verify fail-closed cross-platform vendor/DMI routing guards on R8 boards.
    {
        const std::string wrongGpt =
            std::string("{\"schema\":1,\"board\":\"gpt\",\"action\":\"") +
            sampleGptAction + "\",\"pci_vendor\":32902,\"inputs\":{}}";
        const auto res = decodeBoardPanelCapture(wrongGpt);
        assert(res.error == -EINVAL);
        assert(res.fields.empty());
    }
    {
        const std::string wrongNvl =
            std::string("{\"schema\":1,\"board\":\"nvl\",\"action\":\"") +
            sampleNvlAction + "\",\"pci_vendor\":4130,\"inputs\":{}}";
        const auto res = decodeBoardPanelCapture(wrongNvl);
        assert(res.error == -EINVAL);
        assert(res.fields.empty());
    }
    {
        const std::string wrongArl =
            std::string("{\"schema\":1,\"board\":\"arl\",\"action\":\"") +
            sampleArlAction + "\",\"pci_vendor\":4130,\"inputs\":{}}";
        const auto res = decodeBoardPanelCapture(wrongArl);
        assert(res.error == -EINVAL);
        assert(res.fields.empty());
    }
    {
        const std::string wrongX870e =
            std::string("{\"schema\":1,\"board\":\"x870e\",\"action\":\"") +
            sampleX870eAction + "\",\"pci_vendor\":4130,\"dmi_product\":\"WRONG BOARD\",\"inputs\":{}}";
        const auto res = decodeBoardPanelCapture(wrongX870e);
        assert(res.error == -EINVAL);
        assert(res.fields.empty());
    }
    {
        const std::string unknownGlobal =
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r8-nonexistent-action-sentinel\","
            "\"pci_vendor\":32902,\"inputs\":{}}";
        const auto res = decodeBoardPanelCapture(unknownGlobal);
        assert(res.error == -EINVAL);
        assert(res.detail == "Unknown shared capture action");
        assert(res.fields.empty());
    }

    // 5. Verify simulateBoardPanelEdit() rejects editing a read-only R8 action.
    {
        const std::string readonlyJson =
            std::string("{\"schema\":1,\"board\":\"global\",\"action\":\"") +
            sampleGlobalReadonly + "\",\"pci_vendor\":32902,\"inputs\":{}}";
        const std::map<std::string, std::string> edits = {{"field", "123"}};
        const auto res = simulateBoardPanelEdit(readonlyJson, edits);
        assert(res.error == -EINVAL);
        assert(res.fields.empty());
    }

    std::cout << "r8_registry_integration_core_test: 18 registries, "
              << r8.size() << " actions (" << editableCount << " editable, "
              << readonlyCount << " readonly), 0 collisions passed\n";
    return 0;
}
