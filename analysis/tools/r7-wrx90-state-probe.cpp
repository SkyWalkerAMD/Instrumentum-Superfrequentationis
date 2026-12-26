// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "json.h"
#include <iostream>

// Each request is two JSON lines: a public board capture and either null or
// the simulated editor overrides. The probe only serializes public results.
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
            const auto values = capture_json::Parser(overrides, BoardPanelCaptureMaxBytes).parse();
            if (values.kind != capture_json::Json::Object) return 2;
            std::map<std::string, std::string> edits;
            for (const auto &item : values.members) {
                if (item.second.kind != capture_json::Json::String) return 2;
                edits.emplace(item.first, item.second.text);
            }
            result = simulateBoardPanelEdit(capture, edits);
        }
        std::vector<std::string> fields;
        for (const auto &field : result.fields) {
            fields.push_back(array({quote(field.control), quote(field.raw),
                                    quote(field.display), boolean(field.visible)}));
        }
        Fields edits;
        for (const auto &edit : result.panelTextEdits)
            edits.emplace_back(edit.control, quote(edit.value));
        std::cout << object({{"error", std::to_string(result.error)}, {"detail", quote(result.detail)},
                             {"panel", quote(result.panel)}, {"fields", array(fields)},
                             {"editors", object(edits)}}) << '\n';
    }
    return std::cin.bad() ? 2 : 0;
}
