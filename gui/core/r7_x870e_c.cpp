// SPDX-License-Identifier: GPL-2.0-only
#include "r7_x870e_c.h"
#include "amd_granite_mapping.h"
#include "amd_pm.h"
#include "bounded_json.h"
#include "r4_x870e_a.h"
#include <cmath>
#include <cstring>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Word = std::uint32_t;
constexpr std::size_t slots = 8;
constexpr char quirk[] = "x870e_mp5_core_counter_recovery_averages_gated_zero";

void keys(const Json &value, std::initializer_list<const char *> required, const char *optional = nullptr) {
    check(value.kind == Json::Object, "Expected an MP5 counter input object");
    for (const auto key : required) check(value.has(key), "Missing MP5 counter input member");
    const std::size_t extra = optional && value.has(optional) ? 1u : 0u;
    check(value.members.size() == required.size() + extra, "Unexpected MP5 counter input member");
}
Word number(const Json &object, const char *key, unsigned maximum = UINT32_MAX) {
    return capture_json::uint(object.at(key), maximum);
}
const std::vector<Json> &fixed(const Json &object, const char *key, std::size_t count) {
    const auto &array = object.at(key);
    check(array.kind == Json::Array && array.items.size() == count, "Wrong MP5 counter capture array width");
    return array.items;
}
const char *boolean(bool value) { return value ? "true" : "false"; }
bool finiteBits(Word value) { return (value & 0x7f800000u) != 0x7f800000u; }
float asFloat(Word value) {
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559, "MP5 requires binary32");
    check(finiteBits(value), "MP5 producer inputs and retained rates must be finite binary32");
    float result;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}
Word asBits(float value) {
    check(std::isfinite(value), "MP5 counter calculation exceeds the finite binary32 range");
    Word result;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}

// RECIP0.S and the collection-count helper are observed boundaries. Their
// implementation-specific approximation for other divisors comes from the file.
float inverse(const Json &input, const char *key, unsigned divisor) {
    check(divisor != 0, "Zero elapsed on an accepted MP5 core response has an unverified reciprocal");
    int exponent = 0;
    const bool exact = std::frexp(static_cast<float>(divisor), &exponent) == 0.5f;
    if (!input.has(key)) {
        check(exact, "Supply the MP5 reciprocal bits for a non-power-of-two divisor");
        return std::ldexp(1.0f, 1 - exponent);
    }
    const float captured = asFloat(number(input, key));
    check(captured > 0 && (!exact || captured == std::ldexp(1.0f, 1 - exponent)),
          "Invalid MP5 reciprocal for this divisor");
    return captured;
}

// Only validated objects with known keys, arrays, booleans and unsigned integers
// reach this encoder. Preserve the inputs for reimport without any derived fields.
std::string normalized(const Json &value) {
    if (value.kind == Json::Number) return std::to_string(capture_json::uint(value, UINT32_MAX));
    if (value.kind == Json::Boolean) return value.text;
    if (value.kind == Json::Array) {
        std::string array = "[";
        for (const auto &item : value.items) {
            if (array.size() > 1) array += ',';
            array += normalized(item);
        }
        return array + ']';
    }
    check(value.kind == Json::Object, "Unexpected MP5 counter input type");
    std::string object = "{";
    for (const auto &member : value.members) {
        if (object.size() > 1) object += ',';
        object += '"' + member.first + "\":" + normalized(member.second);
    }
    return object + '}';
}

GranitePmCoreRateState initialCore(const Json &source) {
    keys(source, {"timer", "pending_ticks", "elapsed_carry", "word10", "word12", "row4_bits", "row12_bits"});
    GranitePmCoreRateState core;
    core.timer = number(source, "timer");
    core.pendingTicks = number(source, "pending_ticks");
    const auto &carry = source.at("elapsed_carry");
    check(carry.kind == Json::Boolean, "MP5 elapsed carry must be boolean");
    core.elapsedCarry = carry.text == "true";
    core.word10 = number(source, "word10");
    core.word12 = number(source, "word12");
    core.row4Bits = number(source, "row4_bits");
    core.row12Bits = number(source, "row12_bits");
    check(finiteBits(core.row4Bits) && finiteBits(core.row12Bits), "Initial MP5 core rates must be finite");
    return core;
}

GranitePmCoreRateSample collectCore(const Json &source, GranitePmCoreRateState &state) {
    keys(source, {"timer", "completion_status", "response"}, "elapsed_reciprocal_bits");
    GranitePmCoreRateSample sample;
    const Word timer = number(source, "timer");
    sample.intervalTicks = timer - state.timer;
    state.timer = timer;
    const Word accumulated = state.pendingTicks + sample.intervalTicks;
    state.elapsedCarry = state.elapsedCarry || accumulated < state.pendingTicks;
    state.pendingTicks = accumulated;
    sample.statusGated = (number(source, "completion_status") & 0x18000000u) != 0;
    const auto &response = fixed(source, "response", 30);
    std::array<Word, 30> words;
    sample.emptyResponse = true;
    for (std::size_t i = 0; i < words.size(); ++i) {
        words[i] = capture_json::uint(response[i], UINT32_MAX);
        if (words[i]) sample.emptyResponse = false;
    }
    if (sample.statusGated || sample.emptyResponse) {
        // MP5 0x2c61a clears the published rates. The counters and elapsed
        // accumulation survive, and collection still includes these zeros.
        sample.action = GranitePmCoreRateAction::GatedZero;
        state.row4Bits = 0;
        state.row12Bits = 0;
    } else if (state.elapsedCarry) {
        // 0x2c4a7 clears the carry and skips both rate stores. The low
        // elapsed word, accepted counters and previous rate bits survive.
        sample.action = GranitePmCoreRateAction::RetainedCarry;
        state.elapsedCarry = false;
    } else {
        sample.rateTicks = accumulated;
        const float factor = inverse(source, "elapsed_reciprocal_bits", accumulated) * 100.0f;
        const float rate4 = static_cast<float>(words[10] - state.word10) * factor;
        state.row4Bits = asBits(rate4 * 0.001f);
        state.row12Bits = asBits(static_cast<float>(words[12] - state.word12) * factor);
        state.word10 = words[10];
        state.word12 = words[12];
        state.pendingTicks = 0;
    }
    if (sample.action != GranitePmCoreRateAction::Updated)
        check(!source.has("elapsed_reciprocal_bits"), "The MP5 core did not use an elapsed reciprocal");
    sample.after = state;
    return sample;
}

GranitePmTargetRateSample collectTarget(const Json &source, GranitePmTargetRateSample prior) {
    keys(source, {"timer", "counter"}, "elapsed_reciprocal_bits");
    const Word timer = number(source, "timer");
    const Word counter = number(source, "counter");
    // Target latch 0x2d59c and consumer 0x2cae8 are independent of core status.
    prior.intervalTicks = timer - prior.timer;
    prior.timer = timer;
    if (prior.intervalTicks) {
        const float delta = static_cast<float>(counter - prior.acceptedCounter);
        const float scaled = delta * 0.1f;
        prior.row6Bits = asBits(scaled * inverse(source, "elapsed_reciprocal_bits", prior.intervalTicks));
        prior.acceptedCounter = counter;
    } else {
        check(!source.has("elapsed_reciprocal_bits"), "The MP5 target did not use an elapsed reciprocal");
    }
    return prior;
}

GranitePmRateWord compareWord(const std::vector<std::uint8_t> &pm, unsigned offset, float mean) {
    GranitePmRateWord word;
    word.offset = offset;
    word.simulated = asBits(mean);
    for (unsigned i = 0; i < 4; ++i) word.captured |= static_cast<Word>(pm[offset + i]) << (8 * i);
    return word;
}
const char *actionName(GranitePmCoreRateAction action) {
    if (action == GranitePmCoreRateAction::GatedZero) return "gated_zero";
    if (action == GranitePmCoreRateAction::RetainedCarry) return "retained_elapsed_carry";
    return "updated";
}
void writeSample(std::ostream &out, const GranitePmRateSample &sample) {
    out << "{\"cores\":[";
    for (std::size_t i = 0; i < sample.cores.size(); ++i) {
        if (i) out << ',';
        const auto &core = sample.cores[i];
        const auto &state = core.after;
        out << "{\"local_slot\":" << i << ",\"action\":\"" << actionName(core.action)
            << "\",\"status_gated\":" << boolean(core.statusGated) << ",\"empty_response\":" << boolean(core.emptyResponse)
            << ",\"timer\":" << state.timer << ",\"interval_ticks\":" << core.intervalTicks << ",\"rate_ticks\":" << core.rateTicks
            << ",\"pending_ticks\":" << state.pendingTicks << ",\"elapsed_carry\":" << boolean(state.elapsedCarry)
            << ",\"accepted_word10\":" << state.word10 << ",\"accepted_word12\":" << state.word12
            << ",\"row4_bits\":" << state.row4Bits << ",\"row12_bits\":" << state.row12Bits << '}';
    }
    const auto &target = sample.target;
    out << "],\"target\":{\"action\":\"" << (target.intervalTicks ? "updated" : "retained_zero_elapsed")
        << "\",\"timer\":" << target.timer << ",\"interval_ticks\":" << target.intervalTicks
        << ",\"accepted_counter\":" << target.acceptedCounter << ",\"row6_bits\":" << target.row6Bits << "}}";
}
void writeWord(std::ostream &out, const GranitePmRateWord &word) {
    out << "{\"byte_offset\":" << word.offset << ",\"simulated_word\":" << word.simulated
        << ",\"captured_word\":" << word.captured << ",\"simulated_value\":" << asFloat(word.simulated)
        << ",\"captured_value\":";
    if (finiteBits(word.captured)) out << asFloat(word.captured);
    else out << "null";
    out << ",\"matches_table\":" << boolean(word.captured == word.simulated) << '}';
}
void writeCoreRow(std::ostream &out, const std::array<GranitePmRateWord, slots> &row) {
    out << '[';
    for (std::size_t i = 0; i < row.size(); ++i) {
        if (i) out << ',';
        writeWord(out, row[i]);
    }
    out << ']';
}
std::string report(const GranitePmCounterRatesComparison &comparison) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(std::numeric_limits<float>::max_digits10)
        << "{\"target\":" << comparison.target << ",\"width\":" << comparison.width
        << ",\"compact_ordinal\":" << comparison.compactOrdinal << ",\"sample_count\":" << comparison.samples.size()
        << ",\"same_boot_verified\":false,\"mp5_commit_verified\":false,\"physical_unit_verified\":false,"
           "\"physical_core_binding_verified\":false,\"counter_event_verified\":false,\"timer_hz_verified\":false,"
           "\"runtime_write_enabled\":false,\"hardware_accessed\":false,\"legacy_quirk\":\"" << quirk << "\",\"samples\":[";
    for (std::size_t i = 0; i < comparison.samples.size(); ++i) {
        if (i) out << ',';
        writeSample(out, comparison.samples[i]);
    }
    out << "],\"core_row4\":";
    writeCoreRow(out, comparison.coreRow4);
    out << ",\"core_row12\":";
    writeCoreRow(out, comparison.coreRow12);
    out << ",\"target_row6\":";
    writeWord(out, comparison.targetRow6);
    out << '}';
    return out.str();
}
}

GranitePmCounterRatesComparison compareGranitePmCounterRates(const Json &input, std::uint32_t version,
                                                            const std::vector<std::uint8_t> &pm) {
    keys(input, {"presence_mask", "target", "initial_cores", "initial_target", "samples"}, "sample_count_reciprocal_bits");
    const auto layout = amdGranitePmSlotLayout(version, number(input, "presence_mask", 3));
    check(!layout.error, "MP5 counter input requires a matching Granite PM version and presence mask");
    check(pm.size() == amdPmTableSize(version), "MP5 counters require a complete Granite PM table");
    GranitePmCounterRatesComparison result;
    result.target = number(input, "target", 1);
    check(layout.targetSlots[result.target] >= 0, "The requested MP5 firmware target is absent");
    result.width = layout.width;
    result.compactOrdinal = static_cast<unsigned>(layout.targetSlots[result.target]);
    std::array<GranitePmCoreRateState, slots> cores;
    const auto &initial = fixed(input, "initial_cores", slots);
    for (std::size_t i = 0; i < slots; ++i) cores[i] = initialCore(initial[i]);
    const auto &latch = input.at("initial_target");
    keys(latch, {"timer", "counter", "row6_bits"});
    GranitePmTargetRateSample target;
    target.timer = number(latch, "timer");
    target.acceptedCounter = number(latch, "counter");
    target.row6Bits = number(latch, "row6_bits");
    check(finiteBits(target.row6Bits), "Initial MP5 target rate must be finite");
    const auto &samples = input.at("samples");
    // A complete raw table, normalized source and per-core trace must fit the
    // existing PM capture round-trip limits even at the two-target width.
    check(samples.kind == Json::Array && !samples.items.empty() && samples.items.size() <= 16,
          "An MP5 counter capture requires between one and sixteen complete samples");
    const float normalization = inverse(input, "sample_count_reciprocal_bits", static_cast<unsigned>(samples.items.size()));
    std::array<float, slots> sum4{}, sum12{};
    float sum6 = 0;
    for (const auto &source : samples.items) {
        keys(source, {"cores", "target"});
        const auto &records = fixed(source, "cores", slots);
        GranitePmRateSample sample;
        for (std::size_t i = 0; i < slots; ++i) {
            sample.cores[i] = collectCore(records[i], cores[i]);
            sum4[i] += asFloat(cores[i].row4Bits);
            sum12[i] += asFloat(cores[i].row12Bits);
        }
        target = collectTarget(source.at("target"), target);
        sum6 += asFloat(target.row6Bits);
        sample.target = target;
        result.samples.push_back(sample);
    }
    unsigned matches = 0;
    for (unsigned local = 0; local < slots; ++local) {
        const unsigned slot = 8 * result.compactOrdinal + local;
        auto &a = result.coreRow4[local];
        auto &b = result.coreRow12[local];
        a = compareWord(pm, amdGranitePmCoreWordOffset(result.width, 4, slot), sum4[local] * normalization);
        b = compareWord(pm, amdGranitePmCoreWordOffset(result.width, 12, slot), sum12[local] * normalization);
        matches += static_cast<unsigned>(a.simulated == a.captured) + static_cast<unsigned>(b.simulated == b.captured);
    }
    result.targetRow6 = compareWord(pm, amdGranitePmTargetWordOffset(result.width, 6, result.compactOrdinal), sum6 * normalization);
    matches += static_cast<unsigned>(result.targetRow6.simulated == result.targetRow6.captured);
    result.inputJson = normalized(input);
    result.resultJson = report(result);
    result.summary = "MP5 counter comparison for firmware target " + std::to_string(result.target) + ", storage slot " +
        std::to_string(result.compactOrdinal) + ". " + std::to_string(matches) + " of 17 PM words match across " +
        std::to_string(result.samples.size()) + " collection windows.";
    return result;
}

std::string granitePmCounterRateStatus(const GranitePmCounterRatesComparison &comparison, const AmdPmField &field) {
    if (comparison.samples.empty()) return {};
    const GranitePmRateWord *word = nullptr;
    std::string state;
    if (field.group == "core_storage" && (field.row == 4 || field.row == 12) && field.slot / 8 == comparison.compactOrdinal) {
        const unsigned local = field.slot % 8;
        word = field.row == 4 ? &comparison.coreRow4[local] : &comparison.coreRow12[local];
        unsigned zeros = 0, retained = 0;
        for (const auto &sample : comparison.samples) {
            zeros += static_cast<unsigned>(sample.cores[local].action == GranitePmCoreRateAction::GatedZero);
            retained += static_cast<unsigned>(sample.cores[local].action == GranitePmCoreRateAction::RetainedCarry);
        }
        const auto &last = comparison.samples.back().cores[local];
        if (last.action == GranitePmCoreRateAction::Updated) state = "Last rate uses " + std::to_string(last.rateTicks) + " ticks";
        else if (last.action == GranitePmCoreRateAction::GatedZero) state = "Last rate zero, counters retained";
        else state = "Last rate and counters retained after elapsed carry";
        state += ", " + std::to_string(last.after.pendingTicks) + " ticks pending. Gated zeros " + std::to_string(zeros)
            + ", retained rates " + std::to_string(retained);
    } else if (field.group == "ccd_storage" && field.row == 6 && field.slot == comparison.compactOrdinal) {
        word = &comparison.targetRow6;
        const auto ticks = comparison.samples.back().target.intervalTicks;
        state = ticks ? "Independent target latch, last rate uses " + std::to_string(ticks) + " ticks"
                      : "Target rate and counter retained at zero elapsed ticks";
    }
    if (!word || word->offset != field.offset) return {};
    return state + (word->captured == word->simulated ? ". PM word matches" : ". PM word differs") + ". Unit unverified.";
}
} }
