// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace binary_fixture {
inline std::vector<std::uint8_t> bytes(const std::string &contents) {
    std::vector<std::uint8_t> result(contents.size());
    if (!contents.empty()) std::memcpy(result.data(), contents.data(), contents.size());
    return result;
}
}
