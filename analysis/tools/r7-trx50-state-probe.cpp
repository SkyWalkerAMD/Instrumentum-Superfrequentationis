// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "json.h"
#include <iostream>

// Each pair of lines is the capture verbatim and a JSON map of edit overrides (or null).
int main() {
    using namespace octool::core;
    using namespace octool::cli;
    std::string capture, overrides;
    while (std::getline(std::cin, capture)) {
        if (!std::getline(std::cin, overrides)) return 2;
        BoardPanelResult result;
        if (overrides == "null") {
            result = decodeBoardPanelCapture(capture);
        } else {
            const auto entries = capture_json::Parser(overrides).parse();
            if (entries.kind != capture_json::Json::Object) return 2;
            std::map<std::string, std::string> values;
            for (const auto &item : entries.members) {
                if (item.second.kind != capture_json::Json::String) return 2;
                values.emplace(item.first, item.second.text);
            }
            result = simulateBoardPanelEdit(capture, values);
        }
        std::vector<std::string> fields, editors;
        for (const auto &field : result.fields)
            fields.push_back(array({quote(field.control), quote(field.label), quote(field.raw),
                                    quote(field.display), boolean(field.visible)}));
        for (const auto &edit : result.panelTextEdits)
            editors.push_back(array({quote(edit.control), quote(edit.label), quote(edit.value),
                                     std::to_string(edit.minimumIndex), std::to_string(edit.maximumIndex)}));
        const auto &tmc = result.tmcState;
        std::cout << object({{"error", std::to_string(result.error)}, {"detail", quote(result.detail)},
                             {"board", quote(result.board)}, {"action", quote(result.action)},
                             {"panel", quote(result.panel)}, {"fields", array(fields)}, {"editors", array(editors)},
                             {"enable", std::to_string(result.firstEnableReadback)},
                             {"tmc", array({boolean(tmc.available), std::to_string(tmc.initialWord),
                                            boolean(tmc.requested), std::to_string(tmc.storedWord)})}}) << '\n';
    }
    return std::cin.bad() ? 2 : 0;
}
