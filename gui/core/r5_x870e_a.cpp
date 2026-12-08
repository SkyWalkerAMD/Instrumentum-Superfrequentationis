// SPDX-License-Identifier: GPL-2.0-only
#include "r5_x870e_a.h"
#include "amd_granite_mapping.h"
#include "amd_pm.h"
#include "bounded_json.h"
#include "r4_x870e_a.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

float fromBits(std::uint32_t bits) {
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559, "binary32 required");
    check((bits & 0x7f800000u) != 0x7f800000u, "Row 8 simulation requires finite binary32 operands");
    float result;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}
std::uint32_t toBits(float value) {
    check(std::isfinite(value), "Row 8 simulation exceeds the finite binary32 range");
    std::uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}
const char *boolean(bool value) { return value ? "true" : "false"; }

// Only finite binary32, unsigned numeric input fields are serialized. Keep a
// canonical copy of consumed inputs; imported derived results are never trusted.
std::uint32_t number(const Json &object, const char *key, std::string &record,
                     std::uint32_t maximum = UINT32_MAX) {
    const auto n = capture_json::uint(object.at(key), maximum);
    if (record.size() > 1) record += ',';
    record += '"';
    record += key;
    record += "\":" + std::to_string(n);
    return n;
}
float reciprocal(const Json &object, const char *key, float divisor, std::string &record) {
    check(divisor != 0.0f, "The zero-divisor row 8 reciprocal is unverified");
    int exponent = 0;
    const bool exact = std::frexp(divisor, &exponent) == 0.5f && exponent >= -125 && exponent <= 127;
    // RECIP0.S and helper 0x327b0 are observed boundaries. Infer their
    // result only for an exact power of two with a normal reciprocal.
    if (!object.has(key)) {
        check(exact, "Supply the captured reciprocal bits for this row 8 divisor");
        return std::ldexp(1.0f, 1 - exponent);
    }
    const float observed = fromBits(number(object, key, record));
    check(!exact || observed == std::ldexp(1.0f, 1 - exponent), "Captured reciprocal conflicts with the exact power-of-two case");
    return observed;
}
std::uint32_t reconstructed(unsigned shift, std::uint32_t low, std::uint32_t high, std::uint32_t tag) {
    // 0x2cb36..0x2cb89. Xtensa shift instructions use the low five bits,
    // but the unsigned comparison uses the subtraction with the full byte.
    const unsigned tagBit = ((tag >> 4) & 63u) - shift - 1u;
    return (low >> (shift & 31u)) + (high << ((32u - shift) & 31u)) +
           (1u << (tagBit < 32u ? tagBit : 0u));
}
}

GranitePmPowerTag decodeGranitePmPowerTag(const std::vector<std::uint8_t> &pm) {
    GranitePmPowerTag tag;
    if (pm.size() <= GranitePmPowerTagOffset) return tag;
    tag.byteCount = static_cast<unsigned>(std::min<std::size_t>(4, pm.size() - GranitePmPowerTagOffset));
    constexpr char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < tag.byteCount; ++i) {
        const auto byte = pm[GranitePmPowerTagOffset + i];
        tag.bytesHex += digits[byte >> 4];
        tag.bytesHex += digits[byte & 15];
    }
    // SMU 0x2d113..0x2d14e. The 301-word copy sees a null source for
    // index 295 and leaves the four bytes written by the formatter intact.
    if (tag.bytesHex == "41432020") tag.label = "AC  ";
    if (tag.bytesHex == "44432020") tag.label = "DC  ";
    return tag;
}

GranitePmProducerComparison compareGranitePmPowerTag(const Json &input, const GranitePmPowerTag &observed) {
    GranitePmProducerComparison result;
    std::string source = "{";
    const auto prior = number(input, "previous_flag", source, 255);
    const auto permit = number(input, "permit_byte", source, 255);
    const auto request = number(input, "requested_flag", source, 1);
    // SMU setters 0x1e30c and 0x1e364 only update byte[0x82d8] if
    // byte[0x8170] equals one. All other values produce status 0xff.
    const auto after = permit == 1 ? request : prior;
    const std::string label = after ? "DC  " : "AC  ";
    result.inputJson = source + "}";
    result.resultJson = "{\"flag_after\":" + std::to_string(after) +
        ",\"response_code\":" + std::to_string(permit == 1 ? 1 : 255) +
        ",\"firmware_label\":\"" + label + "\",\"matches_table\":" +
        (observed.byteCount == 4 ? boolean(observed.label == label) : "null") + "}";
    result.summary = std::string("Common word 295 setter ") + (permit == 1 ? "accepted" : "rejected") +
        ", simulated tag " + label.substr(0, 2) + ".";
    return result;
}

GranitePmProducerComparison compareGranitePmRow8(const Json &input, std::uint32_t version,
                                                 const std::vector<std::uint8_t> &pm) {
    GranitePmProducerComparison result;
    std::string source = "{";
    const auto mask = number(input, "presence_mask", source, 3);
    const auto target = number(input, "target", source, 1);
    const auto layout = amdGranitePmSlotLayout(version, mask);
    check(!layout.error && layout.targetSlots[target] >= 0, "Row 8 requires a present target in this Granite PM layout");
    check(pm.size() == amdPmTableSize(version), "Row 8 comparison requires a complete Granite PM table");
    const unsigned slot = static_cast<unsigned>(layout.targetSlots[target]);
    const unsigned offset = amdGranitePmTargetWordOffset(layout.width, 8, slot);
    std::uint32_t timer = number(input, "previous_timer", source);
    std::uint32_t count = number(input, "previous_count", source);
    float raw = fromBits(number(input, "previous_source_bits", source));
    const auto &windows = input.at("windows");
    check(windows.kind == Json::Array, "Row 8 windows must be an array");
    // The exported capture includes the complete PM word inspector, normalized
    // input and one derived result per window. Keep it within the existing
    // 1 MiB / 65536-node import bounds even for a two-target table.
    const auto n = windows.items.size();
    check(n <= 256, "A row 8 capture supports at most 256 collection windows");
    const float normalization = n ? reciprocal(input, "window_count_reciprocal_bits", static_cast<float>(n), source) : 1.0f;
    std::string states = "[";
    source += ",\"windows\":[";
    float sum = 0.0f;
    for (const auto &window : windows.items) {
        std::string sample = "{";
        const auto gate = number(window, "gate", sample, 255);
        const auto now = number(window, "timer", sample);
        const float parameter = fromBits(number(window, "parameter_bits", sample));
        // Both initializers pass index 0. The collector uses the factor in
        // this target's first state block, including when only target 1 exists.
        const float factor = parameter * 0.05f;
        const std::uint32_t elapsed = now - timer;
        if (gate) timer = now;
        const bool updates = gate && elapsed;
        if (updates) {
            const auto shift = number(window, "shift", sample, 255);
            const auto low = number(window, "counter_low", sample);
            const auto high = number(window, "counter_high", sample);
            const auto tag = number(window, "counter_tag", sample);
            const auto next = reconstructed(shift, low, high, tag);
            const float tickInverse = reciprocal(window, "elapsed_reciprocal_bits", static_cast<float>(elapsed), sample);
            const float parameterInverse = reciprocal(window, "parameter_reciprocal_bits", parameter, sample);
            const float signedPower = (shift & 31u) == 31u ? -2147483648.0f : static_cast<float>(1u << (shift & 31u));
            const float scale = signedPower * parameterInverse;
            const float rate = tickInverse * (scale * 100.0f);
            raw = static_cast<float>(next - count) * rate;
            count = next;
        }
        // legacy_quirk granite_mp5_target_row8_retains_gated_counter:
        // gated acquisition leaves the previous count and source intact, yet
        // every collection multiplies that source by the current coefficient.
        const float weighted = raw * factor;
        sum = std::fma(weighted, 1.0f / 65536.0f, sum);
        if (states.size() > 1) { states += ','; source += ','; }
        source += sample + "}";
        states += std::string("{\"source_updated\":") + boolean(updates) +
            ",\"timer_after\":" + std::to_string(timer) + ",\"count_after\":" + std::to_string(count) +
            ",\"source_bits\":" + std::to_string(toBits(raw)) + ",\"factor_bits\":" + std::to_string(toBits(factor)) +
            ",\"accumulator_bits\":" + std::to_string(toBits(sum)) + "}";
    }
    const std::uint32_t simulated = toBits(sum * normalization);
    std::uint32_t captured = 0;
    for (unsigned i = 0; i < 4; ++i) captured |= std::uint32_t(pm[offset+i]) << (8*i);
    result.inputJson = source + "]}";
    result.resultJson = "{\"windows\":" + states + "],\"target\":" + std::to_string(target) +
        ",\"slot\":" + std::to_string(slot) + ",\"byte_offset\":" + std::to_string(offset) +
        ",\"simulated_word\":" + std::to_string(simulated) + ",\"captured_word\":" + std::to_string(captured) +
        ",\"matches_table\":" + boolean(captured == simulated) + ",\"legacy_quirk\":\"" + GranitePmRow8RetentionQuirk +
        "\",\"same_boot_verified\":false,\"physical_unit_verified\":false}";
    result.summary = "Simulated target row 8 " + std::string(captured == simulated ? "matches" : "differs from") +
        " the supplied PM word at byte offset " + std::to_string(offset) + ".";
    return result;
}
} }
