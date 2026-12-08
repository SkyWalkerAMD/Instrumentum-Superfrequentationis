// SPDX-License-Identifier: GPL-2.0-only
// Keep both board decoders in one process while replaying newline-delimited captures.
#include "board_panel.h"
#include <iostream>
#include <string>

int main() {
    std::string capture;
    while (std::getline(std::cin, capture)) {
        const auto result = octool::core::decodeBoardPanelCapture(capture);
        std::cout << result.error << '\t' << result.panel << '\t' << result.w790PanelEdits.size()
                  << '\t' << result.fields.size() << '\n';
        for (const auto &field : result.fields)
            std::cout << field.control << '\t' << field.raw << '\t' << field.display
                      << '\t' << field.visible << '\n';
        std::cout.flush();
    }
    return std::cin.eof() ? 0 : 1;
}
