// SPDX-License-Identifier: GPL-2.0-only
// Keep both panel families in one process, including fields with multiline traces.
#include "board_panel.h"
#include "bounded_json.h"
#include "json.h"
#include <iostream>
#include <map>
#include <string>
#include <vector>

int main() {
    namespace core = octool::core;
    namespace cli = octool::cli;
    std::string line;
    while (std::getline(std::cin, line)) {
        const auto delimiter = line.find('\t');
        core::BoardPanelResult result;
        if (delimiter == std::string::npos) {
            result = core::decodeBoardPanelCapture(line);
        } else {
            const auto encoded = line.substr(delimiter + 1);
            const auto edits = core::capture_json::Parser(encoded, core::BoardPanelCaptureMaxBytes).parse();
            std::map<std::string, std::string> overrides;
            if (edits.kind != core::capture_json::Json::Object) return 2;
            for (const auto &item : edits.members) {
                if (item.second.kind != core::capture_json::Json::String) return 2;
                overrides.emplace(item.first, item.second.text);
            }
            result = core::simulateBoardPanelEdit(line.substr(0, delimiter), overrides);
        }
        std::vector<std::string> fields, labels;
        for (const auto &field : result.fields) {
            fields.push_back(cli::array({cli::quote(field.control), cli::quote(field.raw),
                                         cli::quote(field.display), cli::boolean(field.visible)}));
            labels.push_back(cli::quote(field.label));
        }
        cli::Fields edits;
        for (const auto &control : result.panelTextEdits)
            edits.emplace_back(control.control, cli::quote(control.value));
        std::cout << cli::object({{"error", std::to_string(result.error)}, {"panel", cli::quote(result.panel)},
                                  {"fields", cli::array(fields)}, {"labels", cli::array(labels)},
                                  {"edits", cli::object(edits)}}) << std::endl;
    }
    return std::cin.eof() ? 0 : 1;
}
