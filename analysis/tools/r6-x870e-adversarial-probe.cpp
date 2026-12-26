// SPDX-License-Identifier: GPL-2.0-only
// Expose the same PM snapshot and binary HOB comparison used by the GUI and CLI.
#include "amd_pm.h"
#include "r4_x870e_a.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

static std::string readFile(const char *path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Could not open the capture");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

int main(int argc, char **argv) {
    using namespace octool::core;
    if (argc == 3 && std::string(argv[1]) == "pm") {
        const auto snapshot = parseAmdPmCapture(readFile(argv[2]));
        std::cout << "{\"error\":" << snapshot.error << ",\"pm\":" << amdPmJson(snapshot) << "}\n";
        return 0;
    }
    if (argc == 5 && std::string(argv[1]) == "hob") {
        const auto header = readFile(argv[2]);
        const auto data = readFile(argv[3]);
        const auto status = decodeAmdGraniteCoreStatus({header.begin(), header.end()});
        const auto version = static_cast<std::uint32_t>(std::stoul(argv[4], nullptr, 0));
        const auto result = compareAmdGraniteHobPmTargetRow(status, {data.begin(), data.end()}, version, 8);
        std::cout << "{\"error\":" << result.error << ",\"common_service_words\":"
                  << granitePmCommonWordsJson(result.commonServiceWords) << "}\n";
        return 0;
    }
    return 2;
}
