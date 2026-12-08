// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace octool { namespace core {
namespace capture_json { struct Json; }

constexpr unsigned GranitePmPowerTagOffset = 295u * 4u;
constexpr char GranitePmRow8RetentionQuirk[] = "granite_mp5_target_row8_retains_gated_counter";
struct GranitePmPowerTag {
    unsigned byteCount = 0;
    std::string bytesHex, label;
};

// Physical power source and runtime firmware identity are not encoded in this word.
GranitePmPowerTag decodeGranitePmPowerTag(const std::vector<std::uint8_t> &pm);

struct GranitePmProducerComparison {
    std::string inputJson, resultJson, summary;
};

// BIOS 2503 / SMU 98.84.0. Both are offline diagnostics for caller-supplied
// firmware-local inputs. Input JSON is retained for reproducible capture export.
GranitePmProducerComparison compareGranitePmRow8(const capture_json::Json &input,
                                                 std::uint32_t version,
                                                 const std::vector<std::uint8_t> &pm);
GranitePmProducerComparison compareGranitePmPowerTag(const capture_json::Json &input,
                                                     const GranitePmPowerTag &observed);
} }
