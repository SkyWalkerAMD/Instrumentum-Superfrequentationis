// SPDX-License-Identifier: GPL-2.0-only
#include "amd_pm.h"
#include "bounded_json.h"
#include "r7_x870e_c.h"
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace octool::core;
namespace {
using capture_json::Json;
using Word = std::uint32_t;
unsigned checks = 0, valid = 0, rejected = 0;

void expect(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
    ++checks;
}
Json parse(const std::string &s) {
    return capture_json::Parser(s, amdPmCaptureMaximumBytes, 65536).parse();
}
std::string fixture(const std::string &name) {
    const std::string path = __FILE__;
    const auto folder = path.substr(0, path.find_last_of("/\\") + 1);
    std::ifstream in(folder + "../../analysis/fixtures/r7-x870e-c-counter-rates-" + name + ".json", std::ios::binary);
    if (!in) throw std::runtime_error("Missing X870E counter capture");
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
Json integer(Word n) { return parse(std::to_string(n)); }
Word bits(float f) {
    Word word;
    std::memcpy(&word, &f, sizeof(word));
    return word;
}
Json &member(Json &obj, const std::string &key) { return obj.members.at(key); }
std::vector<Json> &windows(Json &src) { return member(src, "samples").items; }
Json &core(Json &src, unsigned sample, unsigned local) {
    return member(windows(src).at(sample), "cores").items.at(local);
}
Json &target(Json &src, unsigned sample) { return member(windows(src).at(sample), "target"); }

GranitePmCounterRatesComparison compare(const Json &source, const AmdPmSnapshot &pm) {
    auto result = compareGranitePmCounterRates(source, pm.version, pm.raw);
    ++valid;
    return result;
}
void reject(const Json &source, const AmdPmSnapshot &pm) {
    try { compareGranitePmCounterRates(source, pm.version, pm.raw); }
    catch (const std::invalid_argument &) { ++rejected; return; }
    throw std::runtime_error("Invalid MP5 input was accepted");
}

void publicFixture(const std::string &source, bool gated) {
    const auto pm = parseAmdPmCapture(source);
    expect(pm.error == 0 && pm.graniteRidge, "Native PM import failed");
    const auto &rates = pm.counterRatesComparison;
    expect(rates.width == 1 && rates.compactOrdinal == 0 && rates.target == (gated ? 1u : 0u), "Compact ordinal");
    expect(pm.detail.find("17 of 17 PM words match") != std::string::npos, "Missing user-visible match count");
    const auto &sample = rates.samples.at(0);
    expect(sample.cores[0].intervalTicks == 16, "First interval");
    if (gated) {
        expect(rates.samples.size() == 2, "Two collected samples");
        expect(sample.cores[0].action == GranitePmCoreRateAction::GatedZero && sample.cores[0].statusGated &&
               !sample.cores[0].emptyResponse, "Status 27 gate");
        expect(sample.cores[0].after.row4Bits == 0 && sample.cores[0].after.row12Bits == 0, "Published gated zeros");
        expect(sample.cores[0].rateTicks == 0 && sample.cores[0].after.pendingTicks == 16 &&
               sample.cores[0].after.word10 == 64 && sample.cores[0].after.word12 == 64, "Retained core baseline");
        const auto &second = rates.samples.at(1).cores[0];
        expect(second.rateTicks == 32 && second.after.pendingTicks == 0 &&
               second.after.word10 == 87 && second.after.word12 == 108, "Recovered after two intervals");
        expect(rates.coreRow4[0].simulated == 0x3d133334 && rates.coreRow12[0].simulated == 0x42898000 &&
               rates.targetRow6.simulated == 0x3e000000, "Original two-sample PM words");
        expect(sample.target.intervalTicks == 16 && sample.target.acceptedCounter == 72, "Independent target latch");
    } else {
        expect(rates.samples.size() == 1, "One collected sample");
        const auto &s = sample.cores[0];
        expect(s.action == GranitePmCoreRateAction::RetainedCarry && !s.after.elapsedCarry &&
               s.after.pendingTicks == 8 && s.after.word10 == 64 && s.after.word12 == 64, "Retained on carry");
        expect(rates.coreRow4[0].simulated == bits(1.25f) && rates.coreRow12[0].simulated == bits(6.5f),
               "Retained core display words");
        expect(sample.target.intervalTicks == 0 && sample.target.acceptedCounter == 64 &&
               rates.targetRow6.simulated == bits(0.25f), "Retained target on zero elapsed");
    }
    expect(rates.coreRow4[0].offset == 0x534 && rates.coreRow12[0].offset == 0x634 && rates.targetRow6.offset == 0x70c,
           "One-target scatter offsets");
    const auto &field = pm.firmwareCores.at(4 * 8);
    expect(field.unit == "unverified" && field.raw == rates.coreRow4[0].captured && field.producerKind == "counter_rate",
           "Existing PM core field identity");
    const auto text = granitePmCounterRateStatus(rates, field);
    expect(text.find(gated ? "32 ticks" : "retained after elapsed carry") != std::string::npos, "Core status text");
    expect(text.find(gated ? "Gated zeros 1" : "retained rates 1") != std::string::npos, "Gated and retained counts");
    const auto &targetField = pm.firmwareCcds.at(6);
    expect(targetField.unit == "unverified" && targetField.raw == rates.targetRow6.captured, "Existing PM target field");
    expect(granitePmCounterRateStatus(rates, targetField).find(gated ? "Independent target latch" : "zero elapsed")
           != std::string::npos, "Target status text");
    expect(granitePmCounterRateStatus(rates, pm.firmwareCores.front()).empty(), "Unrelated row");
    const auto serialized = amdPmJson(pm);
    const auto imported = parseAmdPmCapture(serialized);
    expect(imported.error == 0 && imported.counterRatesComparison.resultJson == rates.resultJson &&
           imported.counterRatesComparison.inputJson == rates.inputJson, "Export/import stability");
    const auto result = parse(serialized).at("granite_counter_rates_comparison");
    for (const auto key : {"same_boot_verified", "mp5_commit_verified", "physical_unit_verified", "timer_hz_verified",
                          "physical_core_binding_verified", "counter_event_verified", "runtime_write_enabled", "hardware_accessed"})
        expect(capture_json::equals(result.at(key), Json::Boolean, "false"), "Verification flag");
    expect(result.at("legacy_quirk").text == "x870e_mp5_core_counter_recovery_averages_gated_zero", "Legacy quirk id");
    std::string forged = source;
    forged.insert(forged.find_last_of('}'), ",\"granite_counter_rates_comparison\":{\"mp5_commit_verified\":true}");
    expect(parseAmdPmCapture(forged).counterRatesComparison.resultJson == rates.resultJson, "Recompute supplied results");
    const std::string cli = "{\"schema_version\":1,\"command\":\"amd-pm-decode\",\"data\":{\"pm\":" + serialized + "}}";
    expect(parseAmdPmCapture(cli).counterRatesComparison.resultJson == rates.resultJson, "CLI report reimport");
    auto rawOnly = decodeAmdPm(pm.raw, pm.version);
    rawOnly = parseAmdPmCapture(amdPmJson(rawOnly));
    expect(!rawOnly.error && rawOnly.counterRatesComparison.samples.empty() &&
           granitePmCounterRateStatus(rawOnly.counterRatesComparison, field).empty() &&
           rawOnly.firmwareCores.at(4 * 8).raw == field.raw, "Ordinary PM file without separate producer observations");
    auto invalidSource = source;
    const auto index = invalidSource.find("\"presence_mask\"");
    expect(index != std::string::npos, "Fixture mask");
    invalidSource.replace(index, sizeof("\"presence_mask\"") - 1, "\"invalid_mask\"");
    const auto invalidCapture = parseAmdPmCapture(invalidSource);
    expect(invalidCapture.error == -EINVAL && invalidCapture.counterRatesComparison.samples.empty(),
           "Invalid capture has no partially published comparison");
}

void coreStates(const Json &original, const AmdPmSnapshot &pm) {
    for (Word status : {0u, 1u << 26, 1u << 27, 1u << 28, 3u << 27}) {
        for (bool empty : {false, true}) {
            auto src = original;
            auto &record = core(src, 0, 0);
            member(record, "completion_status") = integer(status);
            auto &response = member(record, "response").items;
            response.assign(30, integer(0));
            if (!empty) response.back() = integer(1);
            const auto out = compare(src, pm);
            const auto &first = out.samples[0].cores[0];
            expect(first.emptyResponse == empty && first.statusGated == ((status & 0x18000000u) != 0), "Whole-record gate");
            const bool gated = empty || (status & 0x18000000u);
            expect(first.action == (gated ? GranitePmCoreRateAction::GatedZero : GranitePmCoreRateAction::Updated), "Gate decision");
            expect(first.after.word10 == (gated ? 64u : 0u) &&
                   out.samples[1].cores[0].rateTicks == (gated ? 32u : 16u), "Recovery after status/block gate");
            expect(out.targetRow6.simulated == 0x3e000000, "Core gate affected target");
        }
    }
    auto src = original;
    auto &state = member(src, "initial_cores").items[0];
    member(state, "pending_ticks") = integer(0xfffffff8);
    const auto saved = compare(src, pm);
    expect(saved.samples[0].cores[0].after.elapsedCarry && saved.samples[0].cores[0].after.pendingTicks == 8,
           "Gated sample preserves overflow carry");
    expect(saved.samples[1].cores[0].action == GranitePmCoreRateAction::RetainedCarry &&
           saved.samples[1].cores[0].after.pendingTicks == 24 && !saved.samples[1].cores[0].after.elapsedCarry &&
           saved.samples[1].cores[0].after.word10 == 64 && saved.coreRow4[0].simulated == 0,
           "Following valid sample clears carry and retains the gated zero");

    src = original;
    windows(src).resize(1);
    auto &rec = core(src, 0, 0);
    member(rec, "completion_status") = integer(0);
    member(rec, "timer") = integer(67);
    member(target(src, 0), "timer") = integer(67);
    rec.members.emplace("elapsed_reciprocal_bits", integer(bits(1.0f / 3.0f)));
    target(src, 0).members.emplace("elapsed_reciprocal_bits", integer(bits(1.0f / 3.0f)));
    const auto nonPower = compare(src, pm);
    expect(nonPower.samples[0].cores[0].rateTicks == 3 && nonPower.samples[0].target.intervalTicks == 3, "Captured reciprocals");
    expect(compare(parse(nonPower.inputJson), pm).resultJson == nonPower.resultJson, "Reciprocal words round trip");

    src = original;
    member(core(src, 0, 0), "completion_status") = integer(0);
    for (unsigned i = 0; i < 2; ++i) {
        const Word tick = i ? 104u : 72u;
        for (unsigned slot = 0; slot < 8; ++slot) member(core(src, i, slot), "timer") = integer(tick);
        member(target(src, i), "timer") = integer(tick);
        member(target(src, i), "counter") = integer(i ? 84u : 80u);
    }
    const auto unequal = compare(src, pm);
    expect(unequal.targetRow6.simulated == bits((0.2f + 0.0125f) * 0.5f) &&
           unequal.targetRow6.simulated != bits(20.0f * 0.1f / 40.0f), "Mean of interval rates");
    expect(granitePmCounterRateStatus(unequal, pm.firmwareCcds[6]).find("PM word differs") != std::string::npos,
           "Mismatch displayed");
}

void layoutsAndLimits(const Json &original, const AmdPmSnapshot &pm) {
    for (unsigned mask : {1u, 2u, 3u}) {
        const unsigned width = mask == 3 ? 2u : 1u;
        const Word version = width == 2 ? 0x620205u : 0x620105u;
        auto decoded = decodeAmdPm(std::vector<std::uint8_t>(amdPmTableSize(version)), version);
        for (unsigned targetId = 0; targetId < 2; ++targetId) {
            if (!(mask & (1u << targetId))) continue;
            auto src = original;
            member(src, "presence_mask") = integer(mask);
            member(src, "target") = integer(targetId);
            const auto out = compare(src, decoded);
            const unsigned ordinal = mask == 3 ? targetId : 0u;
            for (unsigned local = 0; local < 8; ++local) {
                expect(out.coreRow4[local].offset == 0x4b4 + 4 * (32 * width + 8 * ordinal + local), "Core row 4 scatter");
                expect(out.coreRow12[local].offset == 0x4b4 + 4 * (96 * width + 8 * ordinal + local), "Core row 12 scatter");
            }
            expect(out.targetRow6.offset == 0x4b4 + 4 * (150 * width + ordinal), "Target scatter");
            if (width == 2)
                expect(granitePmCounterRateStatus(out, decoded.firmwareCores[4 * 16 + (1 - ordinal) * 8]).empty(), "Other firmware target");
        }
    }
    auto badWord = pm.raw;
    const Word nan = 0x7fa01234;
    for (unsigned i = 0; i < 4; ++i) badWord[0x534 + i] = static_cast<std::uint8_t>(nan >> (8 * i));
    const auto partial = decodeAmdPm(badWord, pm.version);
    const auto nonfinite = compare(original, partial);
    const auto cell = parse(nonfinite.resultJson).at("core_row4").items[0];
    expect(partial.error == -EDOM && nonfinite.coreRow4[0].captured == nan &&
           cell.at("captured_value").kind == Json::Null && cell.at("matches_table").text == "false", "Non-finite stored word");

    auto src = original;
    member(src, "presence_mask") = integer(3);
    const auto first = windows(src).front();
    windows(src).assign(16, first);
    for (unsigned i = 0; i < 16; ++i) {
        for (unsigned slot = 0; slot < 8; ++slot) member(core(src, i, slot), "timer") = integer(80 + i * 16);
        member(target(src, i), "timer") = integer(80 + i * 16);
    }
    auto big = decodeAmdPm(std::vector<std::uint8_t>(2452), 0x620205);
    big.counterRatesComparison = compare(src, big);
    const auto encoded = amdPmJson(big);
    const auto imported = parseAmdPmCapture(encoded);
    expect(encoded.size() <= amdPmCaptureMaximumBytes && !imported.error &&
           imported.counterRatesComparison.resultJson == big.counterRatesComparison.resultJson, "Maximum capture reimport");
}

void invalid(const Json &base, const AmdPmSnapshot &pm) {
    auto src = base;
    member(src, "presence_mask") = integer(0); reject(src, pm);
    member(src, "presence_mask") = integer(1); reject(src, pm);
    member(src, "presence_mask") = integer(3); reject(src, pm);
    src = base; member(src, "target") = integer(2); reject(src, pm);
    src = base; member(src, "initial_cores").items.resize(7); reject(src, pm);
    src = base; member(windows(src)[0], "cores").items.resize(9); reject(src, pm);
    src = base; member(core(src, 0, 0), "response").items.resize(29); reject(src, pm);
    src = base; member(core(src, 0, 0), "response").items[0] = parse("4294967296"); reject(src, pm);
    src = base; member(core(src, 0, 0), "response").items[0] = parse("1.00000001"); reject(src, pm);
    src = base; member(src, "initial_cores").items[0].members["elapsed_carry"] = integer(1); reject(src, pm);
    src = base; src.members["same_boot_verified"] = parse("true"); reject(src, pm);
    src = base; core(src, 0, 0).members.erase("completion_status"); reject(src, pm);
    src = base; member(core(src, 0, 1), "timer") = integer(64); reject(src, pm);
    src = base; member(core(src, 0, 1), "timer") = integer(67); reject(src, pm);
    src = base; core(src, 0, 0).members["elapsed_reciprocal_bits"] = integer(bits(0.0625f)); reject(src, pm);
    src = base; core(src, 0, 1).members["elapsed_reciprocal_bits"] = integer(bits(0.125f)); reject(src, pm);
    src = base; windows(src).clear(); reject(src, pm);
    src = base; windows(src).resize(17); reject(src, pm);
    src = base; auto third = windows(src)[1]; windows(src).push_back(third); reject(src, pm);
    src = base; member(src, "initial_target").members["row6_bits"] = integer(0x7f800000); reject(src, pm);
    src = base; member(src, "initial_cores").items[0].members["row12_bits"] = integer(0x7f800001); reject(src, pm);
    reject(base, decodeAmdPm(std::vector<std::uint8_t>(100), pm.version));
    reject(base, decodeAmdPm(std::vector<std::uint8_t>(2844), 0x730204));
}
}

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--capture-lines") {
            std::string line;
            while (std::getline(std::cin, line)) {
                const auto pm = parseAmdPmCapture(line);
                expect(!pm.error && !pm.counterRatesComparison.inputJson.empty(), "Generated capture failed native PM import");
                std::cout << pm.counterRatesComparison.resultJson << '\n';
            }
            return 0;
        }
        const auto saved = fixture("gated");
        publicFixture(saved, true);
        publicFixture(fixture("retained"), false);
        const auto pm = parseAmdPmCapture(saved);
        const auto input = parse(saved).at("granite_counter_rates_input");
        coreStates(input, pm);
        layoutsAndLimits(input, pm);
        invalid(input, pm);
        std::cout << "2 native fixtures, " << valid << " model comparisons, " << rejected
                  << " rejected inputs, " << checks << " expectations passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
