// SPDX-License-Identifier: GPL-2.0-only
// Offline adapter for replay-r3-boundary.py. These readers only consume captured bytes.
#include "amd_granite_core_status.h"
#include "board_panel.h"
#include "intel_memory.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace octool::core;

static std::vector<std::uint8_t> bytes(const char *path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot open captured bytes");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "hob-list") {
        const auto record = locateAmdGraniteCoreStatus(bytes(argv[2]));
        std::cout << record.error << ' ' << record.recordOffset << ' '
                  << record.status.presenceMask << ' ' << record.status.valid << '\n';
        return 0;
    }
    if (argc == 6 && std::string(argv[1]) == "x870e") {
        const auto status = decodeAmdGraniteCoreStatus(bytes(argv[2]));
        const auto row = compareAmdGraniteHobPmRow(status, bytes(argv[3]), std::stoul(argv[4], nullptr, 0),
                                                   std::stoul(argv[5], nullptr, 0));
        std::cout << status.error << ' ' << row.error << ' ' << status.consumerNonzeroStates << '\n';
        for (unsigned target = 0; target < row.targets.size(); ++target) {
            for (unsigned local = 0; local < row.targets[target].size(); ++local) {
                const auto &cell = row.targets[target][local];
                if (cell.pmSlot < 0) continue;
                const auto state = status.targets[target].states[local];
                std::cout << target << ' ' << local << ' ' << cell.pmSlot << ' ' << cell.byteOffset << ' '
                          << cell.raw << ' ' << state << '\n';
            }
        }
        return 0;
    }
    if (argc != 2) return 2;
    const std::string input{std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>()};
    if (std::string(argv[1]) == "z790") {
        const auto snapshot = parseIntelMemoryCapture(input);
        std::cout << snapshot.error << '\n' << intelMemoryJson(snapshot) << '\n';
        return 0;
    }
    if (std::string(argv[1]) != "board" && std::string(argv[1]) != "grid") return 2;
    const auto result = decodeBoardPanelCapture(input);
    const auto &t = result.tmcState;
    if (std::string(argv[1]) == "grid") {
        std::cout << result.error << '\t' << t.gridRead << '\t' << t.gridHighText << '\t' << t.gridLowText << '\n';
        return 0;
    }
    std::cout << result.error << '\t' << result.panel << '\n'
              << t.available << ' ' << t.requested << ' ' << t.highAccepted << ' ' << t.lowAccepted << ' '
              << t.initialWord << ' ' << t.requestedWord << ' ' << t.storedWord << '\n';
    for (const auto &field : result.fields)
        std::cout << field.control << '\t' << field.label << '\t' << field.raw << '\t'
                  << field.display << '\t' << field.visible << '\n';
    return 0;
}
