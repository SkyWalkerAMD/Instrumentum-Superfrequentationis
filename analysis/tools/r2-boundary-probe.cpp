// SPDX-License-Identifier: GPL-2.0-only
// Narrow offline adapter for replay-r2-boundary.py. No hardware session is opened.
#include "amd_pbo.h"
#include "board_panel.h"
#include "intel_memory.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace octool::core;

static std::vector<std::uint8_t> bytes(const char *path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot open capture");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

int main(int argc, char **argv) {
    if (argc == 4 && std::string(argv[1]) == "x870e") {
        const auto result = compareAmdCurveShaperHost(bytes(argv[2]), bytes(argv[3]));
        std::cout << result.error << ' ' << result.matchingBaselines << ' '
                  << result.matchingSavedOffsets << ' ' << result.uploadPrefixMatches << '\n';
        return 0;
    }
    if (argc != 2) return 2;
    const std::string input{std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>()};
    if (std::string(argv[1]) == "z790") {
        const auto snapshot = parseIntelMemoryCapture(input);
        std::cout << snapshot.error << '\n' << intelMemoryJson(snapshot) << '\n';
        return 0;
    }
    if (std::string(argv[1]) != "board") return 2;
    const auto result = decodeBoardPanelCapture(input);
    std::cout << result.error << '\t' << result.panel << '\n';
    for (const auto &field : result.fields)
        std::cout << field.control << '\t' << field.label << '\t' << field.raw << '\t' << field.display << '\n';
    return 0;
}
