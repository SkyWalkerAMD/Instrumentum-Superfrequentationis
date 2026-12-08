// SPDX-License-Identifier: GPL-2.0-only
// Offline probe for check-r4-x870e-adversarial.py. Inputs are supplied files.
#include "r4_x870e_a.h"
#include "r4_x870e_b.h"
#include <cerrno>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace octool::core;

static std::vector<std::uint8_t> readFile(const char *path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Could not open probe input");
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

static const char *category(int error) {
    if (!error) return "ok";
    if (error == -EINVAL) return "invalid";
    if (error == -EMSGSIZE) return "size";
    if (error == -ENOENT) return "missing";
    if (error == -EEXIST) return "ambiguous";
    if (error == -ENOTSUP) return "unsupported";
    return "other";
}

int main(int argc, char **argv) {
    if (argc != 6 && argc != 5) return 2;
    const auto hob = readFile(argv[2]);
    const auto data = readFile(argv[3]);
    if (std::string(argv[1]) == "pm" && argc == 6) {
        const auto status = decodeAmdGraniteCoreStatus(hob);
        const auto version = static_cast<std::uint32_t>(std::stoul(argv[4], nullptr, 0));
        const auto row = static_cast<unsigned>(std::stoul(argv[5], nullptr, 0));
        const auto view = compareAmdGraniteHobPmTargetRow(status, data, version, row);
        std::cout << "{\"outcome\":\"" << category(view.error)
                  << "\",\"quirk\":\"" << view.legacyQuirk << "\",\"cells\":[";
        for (unsigned target = 0; target < view.targets.size(); ++target) {
            if (target) std::cout << ',';
            const auto &c = view.targets[target];
            std::cout << '[' << c.pmSlot << ',' << c.byteOffset << ',' << c.raw << ']';
        }
        std::cout << "]}\n";
        return 0;
    }
    if (std::string(argv[1]) == "apob" && argc == 5) {
        const auto instance = static_cast<std::uint32_t>(std::stoul(argv[4], nullptr, 0));
        const auto pair = compareAmdGraniteApobDescriptor(hob, data, &instance);
        const int group = pair.topology.groups.empty() ? -1 : int(pair.topology.groups[0].storedId);
        std::cout << "{\"outcome\":\"" << category(pair.error) << "\",\"offset\":"
                  << pair.topology.recordOffset << ",\"group\":" << group
                  << ",\"pair\":" << amdGraniteApobPairJson(pair) << "}\n";
        return 0;
    }
    return 2;
}
