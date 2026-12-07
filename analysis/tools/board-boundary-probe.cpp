// SPDX-License-Identifier: GPL-2.0-only
// Host-side adapter for replay-board-boundaries.py. Only the capture decoder is linked.
#include "board_panel.h"
#include <iostream>
#include <iterator>
#include <string>

int main() {
    const std::string capture{std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>()};
    const auto result = octool::core::decodeBoardPanelCapture(capture);
    std::cout << result.error << '\t' << result.panel << '\n';
    for (const auto &field : result.fields) {
        std::cout << field.control << '\t' << field.label << '\t' << field.raw << '\t'
                  << field.display << '\t' << field.visible << '\n';
    }
    return 0;
}
