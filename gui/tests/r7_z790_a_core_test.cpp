// SPDX-License-Identifier: GPL-2.0-only
#include "r7_z790_a.h"
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <locale>
#include <set>
#include <sstream>

using namespace octool::core;
using capture_json::Json;
namespace {
unsigned accepted = 0, rejected = 0;
std::set<std::string> acceptedInputs, rejectedInputs;

std::string file(const std::string &relative) {
    const std::string source = __FILE__;
    const auto path = source.substr(0, source.find_last_of("/\\") + 1) + "../../" + relative;
    std::ifstream input(path, std::ios::binary);
    assert(input);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
Json parse(const std::string &text) { return capture_json::Parser(text).parse(); }
Json fixture(const std::string &name) { return parse(file("analysis/fixtures/" + name + ".json")); }
Json integer(unsigned n) { return parse(std::to_string(n)); }
unsigned integer(const Json &v) { return capture_json::uint(v, UINT32_MAX); }
Json word(unsigned value) { return parse(adl_mmio::hex(value, 8)); }
unsigned hexWord(const std::string &value) { return static_cast<unsigned>(std::stoul(value, nullptr, 16)); }

// These generated capture inputs contain only simple ASCII identifiers and words.
std::string inputText(const Json &value) {
    if (value.kind == Json::String) {
        assert(value.text.find_first_of("\"\\\n\r\t") == std::string::npos);
        return '"' + value.text + '"';
    }
    if (value.kind == Json::Null) return "null";
    if (value.kind != Json::Object && value.kind != Json::Array) return value.text;
    std::string text = value.kind == Json::Object ? "{" : "[";
    for (const auto &member : value.members) {
        if (text.size() > 1) text += ',';
        text += '"' + member.first + "\":" + inputText(member.second);
    }
    for (const auto &item : value.items) {
        if (text.size() > 1) text += ',';
        text += inputText(item);
    }
    return text + (value.kind == Json::Object ? '}' : ']');
}

Json timing(const Json &input) {
    const auto source = inputText(input);
    const auto result = parseIntelMemoryCapture(source);
    assert(result.valid && !result.error && result.offline && result.adlMmioGroup);
    const auto encoded = intelMemoryJson(result);
    const auto restored = parseIntelMemoryCapture(encoded);
    assert(restored.valid && intelMemoryJson(restored) == encoded);
    acceptedInputs.insert(source);
    ++accepted;
    return parse(encoded);
}
BoardPanelResult board(const Json &input) {
    const auto source = inputText(input);
    auto result = decodeBoardPanelCapture(source);
    assert(!result.error && result.panel == "intel_report" && result.panelTextEdits.empty());
    acceptedInputs.insert(source);
    ++accepted;
    return result;
}
const BoardPanelField *find(const BoardPanelResult &board, const std::string &key) {
    for (const auto &field : board.fields) if (field.control == key) return &field;
    return nullptr;
}
const BoardPanelField &field(const BoardPanelResult &board, const std::string &key) {
    const auto *value = find(board, key);
    assert(value && value->visible);
    return *value;
}
std::string formatted(double value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << value;
    return out.str();
}

void nativeTimingCases(const Json &evidence, const Json &sample) {
    const auto &originalReads = sample.at("mmio_reads").items;
    const auto &definitions = evidence.at("timing_fields").items;
    assert(originalReads.size() == 26 && definitions.size() == 15);
    for (const auto &run : evidence.at("timing_cases").items) {
        auto input = sample;
        const auto bank = integer(run.at("bank"));
        if (bank) input.members["rtl"] = parse(R"(["0xffffffffffffffff","0xffffffffffffffff","0x1919191919191900","0xffffffffffffffff"])");
        input.members["set_text_observed"] = run.at("set_text_executed");
        const bool published = run.at("set_text_executed").text == "true";
        const auto &tail = run.at("tail_dwords").items;
        const auto &expectedValues = run.at("tail_values").items;
        const auto staged = integer(run.at("group_rows_staged"));
        auto &reads = input.members["mmio_reads"].items;
        reads.resize(integer(run.at("group_reads_entered")));
        assert(staged == 11u + tail.size() && reads.size() >= staged);
        for (std::size_t i = 0; i < reads.size(); ++i) {
            auto &row = reads[i];
            row.members["offset"] = word(capture_json::word(originalReads[i].at("offset")) + bank * 0x10000u);
            if (i >= 11 && i < staged) row.members["raw"] = tail[i-11];
            if (run.at("mode").text == "kmod") {
                auto record = parse(R"({"completion_reads":[]})");
                if (i < staged) {
                    record.members["completion_reads"] = parse(R"(["0x0000000100000001","0x0000000000000001"])");
                    record.members["returned_word"] = parse(adl_mmio::hex(capture_json::word(row.at("raw")), 16));
                    record.members["request_status"] = parse(R"("ok")");
                }
                row.members.erase("raw");
                row.members["kmod_result"] = record;
            } else if (i >= staged) {
                row.members.erase("raw");
                row.members["mapping_unobserved"] = parse("true");
            }
        }
        const auto page = timing(input);
        assert(integer(page.at("controller")) == bank);
        const auto &rows = page.at("fields").items;
        assert(rows.size() == 26);
        for (std::size_t i = 11; i < rows.size(); ++i) {
            const auto &f = definitions[i-11];
            const auto &row = rows[i];
            assert(row.at("name").text == f.at("name").text && row.at("low").text == f.at("low").text &&
                   row.at("high").text == f.at("high").text);
            assert(capture_json::word(row.at("offset")) == hexWord(f.at("offset").text) + bank * 0x10000u);
            if (i < staged) {
                assert(row.at("accessor_return").text == tail[i-11].text);
                assert(row.at("buffered").text == expectedValues[i-11].text);
            } else assert(row.at("buffered").kind == Json::Null);
            if (published) {
                std::string line = f.at("name").text;
                line.resize(50, ' ');
                assert(row.at("display").text == expectedValues[i-11].text);
                assert(row.at("original_line").text == line + expectedValues[i-11].text + '\n');
            } else assert(row.at("display").kind == Json::Null && row.at("original_line").kind == Json::Null);
            if (i >= reads.size()) assert(row.at("status").text == "not_reached_in_trace");
        }
    }
}

void setTopology(Json &inputs, const Json &run) {
    for (const auto *key : {"type_codes", "group_by_ordinal", "target_by_ordinal"})
        inputs.members[key] = run.at(key);
}

void nativeReportCases(const Json &evidence, const Json &ratioSample, const Json &freqSample) {
    for (const auto &run : evidence.at("detail_reports").items) {
        auto input = ratioSample;
        auto &in = input.members["inputs"];
        setTopology(in, run);
        in.members["ccp_support"] = run.at("ccp_support");
        in.members["reads"] = run.at("ratio_events");
        auto &reads = in.members["reads"].items;
        for (const auto &event : run.at("granular_events").items) reads.push_back(event);
        const auto report = board(input);
        for (const auto *section : {"ratio", "granular"}) {
            const std::string list = std::string(section) + "_rows";
            const auto &rows = run.members.at(list).items;
            for (std::size_t i = 0; i < rows.size(); ++i) {
                const auto &r = rows[i].items;
                const std::string key = section + std::string("_") + std::to_string(i);
                const auto &actual = field(report, key);
                assert(actual.label + ' ' == r[0].text + r[1].text + r[2].text);
                assert(actual.display == formatted(std::stod(r[3].text)));
            }
            assert(!find(report, section + std::string("_") + std::to_string(rows.size())));
        }
    }
    for (const auto &run : evidence.at("frequency_tables").items) {
        auto input = freqSample;
        auto &in = input.members["inputs"];
        setTopology(in, run);
        for (const auto *key : {"group_count", "arl", "first_config_word"}) in.members[key] = run.at(key);
        in.members["bclk_mhz"] = run.at("bclk");
        in.members["reads"] = run.at("original_query_trace");
        const auto report = board(input);
        const auto &rows = run.at("formatted_frequency_fields").items;
        for (std::size_t i = 0; i < rows.size(); ++i)
            assert(field(report, "frequency_" + std::to_string(i)).display == rows[i].text);
        assert(!find(report, "frequency_" + std::to_string(rows.size())));
    }
    for (const auto &native : evidence.at("granular_samples").items) {
        const auto &row = native.items;
        auto input = ratioSample;
        auto &in = input.members["inputs"];
        in.members["type_codes"] = parse(row[0].text == "0" ? "[64]" : "[32]");
        in.members["group_by_ordinal"] = parse("[1]");
        in.members["target_by_ordinal"] = parse("[7]");
        auto &reads = in.members["reads"].items;
        reads.resize(2);
        reads.push_back(reads[1]);
        reads.back().members["ready_low"] = word(hexWord(row[1].text));
        const auto report = board(input);
        char *end = nullptr;
        const double expected = std::strtod(row[2].text.c_str(), &end);
        assert(end && !*end);
        assert(field(report, "granular_0").display == formatted(expected));
    }
}

void rejectsTiming(const Json &in) {
    const auto source = inputText(in);
    const auto output = parseIntelMemoryCapture(source);
    assert(!output.valid && output.error);
    rejectedInputs.insert(source);
    ++rejected;
}
void rejectsBoard(const Json &in) {
    const auto source = inputText(in);
    const auto output = decodeBoardPanelCapture(source);
    assert(output.error && output.fields.empty());
    rejectedInputs.insert(source);
    ++rejected;
}

void coverage(const Json &selfRefresh, const Json &ratios, const Json &frequencies) {
    const auto full = timing(selfRefresh);
    assert(full.at("fields").items[11].at("display").text == "6808");
    auto changes = selfRefresh;
    changes.members["set_text_observed"] = parse("false");
    const auto unpublished = timing(changes);
    assert(unpublished.at("fields").items[25].at("display").kind == Json::Null);
    auto &reads = changes.members["mmio_reads"].items;
    reads.resize(12);
    const auto truncated = timing(changes);
    assert(truncated.at("fields").items[11].at("buffered").text == "6808");
    assert(truncated.at("fields").items[12].at("status").text == "unobserved");
    changes.members["set_text_observed"] = parse("true");
    rejectsTiming(changes);
    changes = selfRefresh;
    auto &row = changes.members["mmio_reads"].items[14];
    row.members.erase("raw");
    row.members["mapped_word_missing"] = parse("true");
    const auto missingValue = timing(changes);
    assert(missingValue.at("fields").items[14].at("original_line").kind == Json::Null);
    assert(missingValue.at("fields").items[15].at("original_line").kind == Json::String);
    row.members.erase("mapped_word_missing");
    row.members["mapping_unobserved"] = parse("true");
    rejectsTiming(changes);
    changes = selfRefresh;
    std::swap(changes.members["mmio_reads"].items[15], changes.members["mmio_reads"].items[16]);
    rejectsTiming(changes);
    changes = selfRefresh;
    changes.members["mmio_reads"].items[11].members["offset"] = word(0x1e440);
    rejectsTiming(changes);

    const auto complete = board(ratios);
    assert(field(complete, "ratio_0").display == "60.5" && field(complete, "ratio_1").display == "59.5");
    assert(field(complete, "topology_2").display == "E / group 0 / target 9");
    changes = ratios;
    changes.members["inputs"].members["reads"].items.resize(1);
    const auto partial = board(changes);
    assert(field(partial, "ratio_0").raw == "0x7654003c / unobserved");
    assert(field(partial, "boundary").raw == "0x26" && !find(partial, "ratio_1"));
    changes = ratios;
    changes.members["inputs"].members["reads"].items[1].members["ready_low"] = parse("null");
    const auto unknown = board(changes);
    assert(field(unknown, "ratio_0").display == "unobserved" && field(unknown, "ratio_1").display == "59.5");
    assert(field(unknown, "granular_0").display == "-75" && !find(unknown, "boundary"));
    for (const auto *key : {"target","ordinal","command"}) {
        changes = ratios;
        changes.members["inputs"].members["reads"].items[1].members[key] =
            std::string(key) == "command" ? parse(R"("0x1c")") : integer(9);
        rejectsBoard(changes);
    }
    changes = ratios;
    changes.members["inputs"].members["ccp_support"] = parse("false");
    rejectsBoard(changes);
    changes = ratios;
    changes.members["inputs"].members["type_codes"].items[1] = integer(0);
    rejectsBoard(changes);
    changes = ratios;
    changes.members["inputs"].members["target_by_ordinal"].items.pop_back();
    rejectsBoard(changes);

    changes = frequencies;
    changes.members["inputs"].members["reads"].items[1].members["ready_low"] = parse("null");
    const auto freq = board(changes);
    assert(field(freq, "frequency_1").display == "unobserved" && field(freq, "frequency_2").display == "E 4289");
    changes.members["inputs"].members["reads"].items[1].members["ready_low"] = word(0);
    assert(field(board(changes), "frequency_1").display == "E 0");
    changes.members["inputs"].members["reads"].items.resize(2);
    const auto ended = board(changes);
    assert(field(ended, "boundary").raw == "0x198" && !find(ended, "frequency_3"));
    changes = frequencies;
    auto &zeroPll = changes.members["inputs"];
    zeroPll.members["type_codes"] = parse("[64,32]");
    zeroPll.members["group_by_ordinal"] = parse("[0,1]");
    zeroPll.members["target_by_ordinal"] = parse("[7,2]");
    zeroPll.members["arl"] = parse("true");
    zeroPll.members["reads"] = parse(R"([{"command":"0x198","ordinal":0,"target":7,"ready_low":"0x00000000"},{"command":"0x26","ordinal":0,"target":7,"ready_low":"0x00000302"},{"command":"0x198","ordinal":1,"target":2,"ready_low":"0x00000000"},{"command":"0x26","ordinal":1,"target":2,"ready_low":"0x00000302"}])");
    const auto zero = board(changes);
    assert(field(zero, "frequency_0").display == "P 49" && field(zero, "frequency_1").display == "E -49");
    changes = frequencies;
    changes.members["inputs"].members["bclk_mhz"] = parse("0");
    rejectsBoard(changes);
    changes = frequencies;
    changes.members["inputs"].members["pci_device"] = integer(0);
    rejectsBoard(changes);
    const auto edited = simulateBoardPanelEdit(inputText(frequencies), {{"ratio_0","10"}});
    assert(edited.error && edited.fields.empty());
    rejectedInputs.insert("panel-edit ratio_0=10 " + inputText(frequencies));
    ++rejected;

    const auto legacy = timing(fixture("r6-z790-refresh-rows"));
    assert(legacy.at("fields").items.size() == 13 && !legacy.at("fields").items[0].has("original_line"));
    assert(field(board(fixture("r6-z790-ocmb-report")), "ratio").display == "41.75");
}
}

int main() {
    const auto text = file("docs/validation/r7-z790-a-rea.json");
    const auto original = capture_json::Parser(text, 262144, 32768).parse();
    const auto timings = fixture("r7-z790-a-self-refresh");
    const auto ratios = fixture("r7-z790-a-core-ratio");
    const auto frequency = fixture("r7-z790-a-core-frequency");
    nativeTimingCases(original, timings);
    nativeReportCases(original, ratios, frequency);
    assert(accepted == 162);
    coverage(timings, ratios, frequency);
    std::cout << accepted << " accepted public captures (" << acceptedInputs.size() << " distinct), "
              << rejected << " expected rejections (" << rejectedInputs.size()
              << " distinct); 162 source-report comparisons plus the signed zero-PLL example\n";
}
