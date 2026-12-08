// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "intel_memory.h"
#include "../../cli/json.h"
#include <iostream>
#include <string>
#include <vector>

namespace {
using namespace octool::core;
using octool::cli::array;
using octool::cli::boolean;
using octool::cli::object;
using octool::cli::quote;

std::string boardResult(const BoardPanelResult &r) {
    std::vector<std::string> fields, editors;
    for (const auto &f : r.fields)
        fields.push_back(array({quote(f.control), quote(f.label), quote(f.raw), quote(f.display), boolean(f.visible)}));
    for (const auto &e : r.panelTextEdits)
        editors.push_back(array({quote(e.control), quote(e.label), quote(e.value)}));
    return object({{"error", std::to_string(r.error)}, {"board", quote(r.board)}, {"panel", quote(r.panel)},
                   {"action", quote(r.action)}, {"detail", quote(r.detail)}, {"fields", array(fields)},
                   {"editors", array(editors)}, {"mc_row", std::to_string(r.w890McRow)},
                   {"legacy_edit_count", std::to_string(r.w790PanelEdits.size() + r.w790LoadlineEdits.size() +
                                                         r.w890McEdits.size() + r.firstEdits.fields.size())}});
}

std::string memoryResult(const IntelMemorySnapshot &s) {
    const auto encoded = s.valid ? intelMemoryJson(s) : "null";
    return object({{"error", std::to_string(s.error)}, {"valid", boolean(s.valid)}, {"offline", boolean(s.offline)},
                   {"version", std::to_string(s.version)}, {"detail", quote(s.detail)}, {"snapshot", encoded},
                   {"values", std::to_string(s.values.size())}, {"registers", std::to_string(s.registers.size())}});
}
}

// Each input line selects one public entry and supplies an entire capture.
int main() {
    for (std::string line; std::getline(std::cin, line);) {
        if (line.size() < 3 || line[1] != '\t') return 2;
        const auto capture = line.substr(2);
        if (line[0] == 'B') std::cout << boardResult(decodeBoardPanelCapture(capture));
        else if (line[0] == 'E') std::cout << boardResult(simulateBoardPanelEdit(capture, {}));
        else if (line[0] == 'M') std::cout << memoryResult(parseIntelMemoryCapture(capture));
        else return 2;
        std::cout << '\n';
    }
    return std::cin.eof() && std::cout ? 0 : 1;
}
