// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "bounded_json.h"

#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

namespace octool { namespace core {

inline int boardEcDisplayValue(int base, std::uint8_t raw) {
    const int magnitude = raw & 0x7f;
    const int offset = (raw & 0x80) ? -magnitude : magnitude;
    return base + 10 * offset;
}

// Simulated Rd_ECSMB_Byte replies in the order the panel requested them.
inline std::vector<std::uint8_t> boardEcReadBytes(
        const capture_json::Json &inputs,
        std::initializer_list<std::pair<unsigned, unsigned>> expected) {
    using namespace capture_json;
    const auto &reads = inputs.at("reads");
    check(reads.kind == Json::Array && reads.items.size() == expected.size(),
          "Incomplete or extra EC read replies");
    std::vector<std::uint8_t> bytes;
    for (const auto &request : expected) {
        const auto &read = reads.items[bytes.size()];
        check(read.kind == Json::Object && read.members.size() == 3,
              "Expected an EC address, command and returned byte");
        check(uint(read.at("address"), 255) == request.first &&
              uint(read.at("command"), 255) == request.second,
              "EC address or command does not match the panel read order");
        bytes.push_back(static_cast<std::uint8_t>(uint(read.at("value"), 255)));
    }
    return bytes;
}

} }
