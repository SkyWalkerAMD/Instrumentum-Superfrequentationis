// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_x870e_a.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {
using namespace octool::core;
using capture_json::Json;
const char *const service = "smu-pm-reply";
const char *const cold = "mp5-cold-calibration";
unsigned accepted = 0, rejected = 0, publicCases = 0;

std::string file(const std::string &relative) {
    const std::string path = __FILE__;
    std::ifstream in(path.substr(0, path.find_last_of("/\\") + 1) + "../../" + relative, std::ios::binary);
    assert(in);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string sample(const char *name) { return file(std::string("analysis/fixtures/r7-x870e-a-") + name + ".json"); }
Json parse(const std::string &s) { return capture_json::Parser(s, 262144, 32768).parse(); }
Json inputs(const char *name) { return parse(sample(name)).at("inputs"); }

std::string full(const std::string &hex, std::size_t digits = 8) {
    assert(hex.size() <= digits + 2 && hex.substr(0, 2) == "0x");
    return "0x" + std::string(digits + 2 - hex.size(), '0') + hex.substr(2);
}

const BoardPanelField &field(const BoardPanelResult &r, const std::string &name) {
    const auto match = std::find_if(r.fields.begin(), r.fields.end(),
        [&](const BoardPanelField &f) { return f.control == name; });
    assert(match != r.fields.end());
    return *match;
}

void evidence(const BoardPanelResult &r) {
    assert(field(r, "same_boot_verified").raw == "false");
    assert(field(r, "mp5_commit_verified").raw == "false");
    assert(r.panelTextEdits.empty());
}

BoardPanelResult run(const Json &input, const char *action = service) {
    BoardPanelResult r;
    r.action = action;
    decodeR7X870eA(input, r);
    assert(!r.error);
    evidence(r);
    ++accepted;
    return r;
}

void reject(const Json &input, const char *action = service) {
    BoardPanelResult r;
    r.action = action;
    try { decodeR7X870eA(input, r); }
    catch (const std::invalid_argument &) { assert(r.fields.empty()); ++rejected; return; }
    assert(false);
}

void append(std::string &s, const std::string &v) {
    if (!s.empty()) s += ',';
    s += v;
}

void selectCases(const Json &original) {
    auto input = inputs("pm-positive");
    auto &events = input.members.at("events").items;
    const Json query = events[0];
    events.clear();
    std::string matches, codes;
    for (const auto &row : original.at("observations").items) {
        events.push_back(query);
        events.back().members.at("id_word").text = full(row.at("transport_word").text);
        const auto r = run(input);
        const bool valid = row.at("valid").text == "1";
        append(matches, valid ? row.at("selector").text : "miss");
        append(codes, row.at("response").text);
        assert(field(r, "selector_id").raw == full(row.at("stored_id").text, 4));
        assert(field(r, "selector_row").raw == row.at("selector").text);
        assert(field(r, "selector_valid").raw == (valid ? "true" : "false"));
        assert(field(r, "selection_rows").raw == matches && field(r, "selector_replies").raw == codes);
    }
    assert(events.size() == 25);
}

void cycleCases(const Json &cycles) {
    const auto base = inputs("pm-positive");
    for (const auto &row : cycles.at("witnesses").items) {
        auto input = base;
        auto &events = input.members.at("events").items;
        events.resize(4);
        events[0].members.at("id_word").text = full(row.at("query").text);
        events[3].members.at("active_count") = row.at("active_count_input");
        const auto &reads = row.at("ordered_captured_reads").items;
        assert(reads.front().items.at(0).text == "status");
        events[3].members.at("status").text = full(reads[0].items.at(1).text);
        for (std::size_t i = 1; i < reads.size(); ++i) {
            assert(reads[i].items[0].text == "status");
            Json event = parse(R"({"op":"reply","status":"0x00000000"})");
            const auto value = reads[i].items[1].text;
            event.members.at("status").text = full(value);
            if (value == "0x1") {
                assert(reads.at(i+1).items[0].text == "first" && reads.at(i+2).items[0].text == "second");
                event.members["first_word"] = reads.at(i+1).items[1];
                event.members["second_word"] = reads.at(i+2).items[1];
                event.members["first_word"].text = full(event.members["first_word"].text);
                event.members["second_word"].text = full(event.members["second_word"].text);
                i += 2;
            }
            events.push_back(event);
        }
        const auto r = run(input);
        std::string ticks;
        for (const auto &state : row.at("state_countdown_pending").items)
            append(ticks, state.items[0].text + '/' + state.items[1].text + '/' + state.items[2].text);
        assert(field(r, "scheduler_ticks").raw == ticks);
        assert(field(r, "outgoing_word").raw == full(row.at("outgoing_word").text));
        assert(field(r, "pm_294_bits").raw == full(row.at("pm294_bits").text));
        for (const auto &mirror : row.at("mirror_bits").items) assert(field(r, "mirror_bits").raw == full(mirror.text));
        assert(field(r, "reply_divided_bits").raw == full(row.at("local_divided_value_bits").text));
        assert(field(r, "reply_middle_bits").raw == full(row.at("local_middle_byte_scaled_bits").text));
        assert(field(r, "incomplete_replies").raw == row.at("incomplete_reply_counter").text);
        assert(field(r, "external_reply_producer").raw == "unresolved");
    }
    assert(cycles.at("witnesses").items.size() == 8);
}

void reselect(const Json &original) {
    const std::array<const char *, 5> ids{{"0x000073df","0x000073f0","0x000073bf","0x00007460","0x0000749f"}};
    const auto base = inputs("pm-ready");
    for (const auto &row : original.at("observations").items) {
        auto input = base;
        auto &events = input.members.at("events").items;
        const unsigned first = capture_json::uint(row.at("selector_at_enable"), 4);
        const unsigned current = capture_json::uint(row.at("selector_at_reply"), 4);
        events[0].members.at("id_word").text = ids[first];
        events[4].members.at("id_word").text = ids[current];
        const auto r = run(input);
        assert(field(r, "pm_fallback_rows").raw == std::to_string(first) + ',' + std::to_string(current));
        assert(field(r, "enable_replies").raw == "1,1,255" && field(r, "selector_valid").raw == "false");
        assert(field(r, "selector_row").raw == std::to_string(current) && field(r, "pending").raw == "false");
        assert(field(r, "pm_294_bits").raw == full(row.at("pm294_bits").text));
        assert(field(r, "mirror_bits").raw == full(row.at("mirror_bits").items[0].text));
    }
    assert(original.at("observations").items.size() == ids.size());
}

void transitions() {
    const auto before = run(inputs("pm-pending")), after = run(inputs("pm-ready"));
    assert(field(before, "pending").raw == "true" && field(after, "pending").raw == "false");
    assert(field(before, "pm_294_bits").raw == "0x41d80000" && field(after, "pm_294_bits").raw == "0x00000000");
    assert(field(before, "reply_first_word").raw.empty() && field(after, "reply_first_word").raw == "0x002a1234");
    assert(field(before, "ordered_reads").raw == "submit-status,reply-status");
    assert(field(after, "ordered_reads").raw == "submit-status,reply-status,reply-status,first-word,second-word");
    assert(field(before, "reply_codes").raw == "3" && field(after, "reply_codes").raw == "3,1");
    assert(field(before, "pm_fallback_rows").raw == "1" && field(after, "pm_fallback_rows").raw == "1,3");
    auto input = inputs("pm-positive");
    auto &events = input.members.at("events").items;
    auto &reply = events.back();
    reply.members.at("second_word").text = "0x00200000";
    auto r = run(input);
    assert(field(r, "reply_divided_bits").raw == "0x4191a000" && field(r, "pm_294_bits").raw == "0x40533333");
    reply.members.at("first_word").text = "0x00010000";
    r = run(input);
    assert(field(r, "reply_middle_bits").raw == "0x3c23d70a" && field(r, "reply_divided_bits").raw == "0x00000000");
    assert(field(r, "outgoing_word").raw == "0x100c3232");
    reply = parse(R"({"op":"reply","status":"0x00000100"})");
    r = run(input);
    assert(field(r, "reply_codes").raw == "2" && field(r, "reply_status").raw == "0x00000100");
    assert(field(r, "pm_294_bits").raw == "0x41d80000" && field(r, "pending").raw == "false");
    events.resize(4);
    events.back().members.at("status").text = "0x00000000";
    r = run(input);
    assert(field(r, "incomplete_requests").raw == "1" && field(r, "reply_outcome").raw == "submission busy");
    events.back().members.at("status").text = "0x00000002";
    r = run(input);
    assert(field(r, "reply_outcome").raw == "submission rejected" && field(r, "pending").raw == "false");
    events.back().members.at("status").text = "0x00000001";
    auto &sources = events.back().members.at("source_bits").items;
    sources[1].text = "0x41480000"; // 12.5 -> 12
    sources[2].text = "0x41780000"; // 15.5 -> 16
    assert(field(run(input), "outgoing_word").raw == "0x100c3232");
    events = {parse(R"({"op":"reply"})")};
    r = run(input);
    assert(field(r, "reply_codes").raw == "2" && field(r, "ordered_reads").raw.empty());
    events = {parse(R"({"op":"select","id_word":"0x000073bf"})"),parse(R"({"op":"enable"})"),events[0]};
    r = run(input);
    assert(field(r, "reply_codes").raw == "2" && field(r, "scheduler_ticks").raw.empty());
}

void calibration(const Json &report) {
    auto input = inputs("cold");
    auto &source = input.members.at("source_words").items;
    std::vector<unsigned> bytes;
    for (const auto &n : source) {
        const unsigned v = capture_json::uint(n, UINT32_MAX);
        for (unsigned shift = 0; shift < 32; shift += 8) bytes.push_back((v >> shift) & 255u);
    }
    std::size_t byte = 0;
    for (unsigned i = 0; i < 167; ++i) {
        input.members.at("record_index").text = std::to_string(i);
        const auto r = run(input, cold);
        unsigned expected = 0;
        const unsigned width = i < 7 ? 4u : 3u;
        for (unsigned j = 0; j < width; ++j) expected |= bytes.at(byte++) << (8u * j);
        assert(std::stoul(field(r, "record_word").raw, nullptr, 16) == expected);
        const auto &reference = report.at("cold_observations").items[1];
        assert(field(r, "record_tail_index").raw == reference.at("count_or_last").text);
        assert(field(r, "record_word_count").raw == reference.at("unpacked_words").text);
        assert(field(r, "unpacker_wrote_parameter").raw == reference.at("key_touched").text);
        assert(field(r, "coefficient_copy_1").raw == reference.at("two_derived_copy_bits").items[0].text);
        assert(field(r, "coefficient_copy_2").raw == reference.at("two_derived_copy_bits").items[1].text);
    }
    assert(byte == 127 * 4);
    for (auto &value : source) value.text = "0";
    auto r = run(input, cold);
    assert(field(r, "record_tail_index").raw == report.at("cold_observations").items[0].at("count_or_last").text);
    assert(field(r, "record_word").raw == "0x00000000" && field(r, "image_parameter_bits").raw == "0x4e39e83a");
    source[6].text = "4294967295";
    r = run(input, cold);
    assert(field(r, "record_tail_index").raw == "6");
    source[7].text = "16777216";
    assert(field(run(input, cold), "record_tail_index").raw == "8");
    r = run(inputs("cold-alternate"), cold);
    assert(field(r, "cold_unpacker_entered").raw == report.at("alternate_boot_observation").at("cold_unpacker_entered").text);
    assert(field(r, "source_word_count").raw == "0" && field(r, "record_word_count").raw == "0");
    assert(std::none_of(r.fields.begin(), r.fields.end(), [](const BoardPanelField &f) { return f.control == "coefficient_copy_1"; }));
}

void malformed() {
    const auto base = inputs("pm-positive"), normal = inputs("cold"), alternate = inputs("cold-alternate");
    auto j = base;
    j.members["same_boot_verified"] = parse("true"); reject(j);
    j = base; j.members.at("firmware").text = "unknown"; reject(j);
    j = base; j.members.at("prior_pm_294_bits").text = "0x123"; reject(j);
    j = base; j.members.at("events").items.clear(); reject(j);
    j = base; j.members.at("events").items.resize(65); reject(j);
    j = base; j.members.at("events").items[0].members.at("id_word").text = "0x000W0000"; reject(j);
    j = base; j.members.at("events").items[1].members["value"] = parse("true"); reject(j);
    j = base; j.members.at("events").items[2].members.at("ticks").text = "6"; reject(j);
    j = base; j.members.at("events").items[2].members.at("ticks").text = "0"; reject(j);
    j = base; j.members.at("events").items[2].members.at("ticks").text = "4"; reject(j);
    j = base; j.members.at("events").items[3].members.at("factor_bits").items.pop_back(); reject(j);
    j = base; j.members.at("events").items[3].members.at("factor_bits").items[1].text = "0x7fc00000"; reject(j);
    j = base; j.members.at("events").items[3].members.at("source_bits").items[0].text = "0x4f800000"; reject(j);
    j = base; j.members.at("events").items[3].members.at("source_bits").items[1].text = "0x4f000000"; reject(j);
    j = base; j.members.at("events").items[3].members.at("active_count").text = "65536"; reject(j);
    j = base; j.members.at("events").items[4].members.erase("second_word"); reject(j);
    j = base; j.members.at("events").items[4].members.at("status").text = "0x00000000"; reject(j);
    j = base; j.members.at("events").items.erase(j.members.at("events").items.begin()+1); reject(j);
    j = base; j.members.at("events").items = {parse(R"({"op":"reply","status":"0x00000000"})")}; reject(j);
    j = normal; j.members.at("source_words").items.pop_back(); reject(j, cold);
    j = normal; j.members.at("source_words").items.push_back(parse("0")); reject(j, cold);
    j = normal; j.members.at("source_words").items[125] = parse("4294967295.1"); reject(j, cold);
    j = normal; j.members.at("record_index").text = "167"; reject(j, cold);
    j = normal; j.members["mp5_commit_verified"] = parse("true"); reject(j, cold);
    j = alternate; j.members.at("packet_mode").text = "2"; reject(j, cold);
    j = alternate; j.members.at("presence_low16").text = "1"; reject(j, cold);
    j = alternate; j.members["source_words"] = normal.at("source_words"); reject(j, cold);
    reject(base, "unknown-action");
}

void publicEntry() {
    for (const char *name : {"pm-pending", "pm-ready", "pm-positive", "cold", "cold-alternate"}) {
        const auto text = sample(name);
        const auto result = decodeBoardPanelCapture(text);
        assert(!result.error && result.board == "x870e" && result.pciVendor == 0x1022);
        assert(result.dmiProduct == "ProArt X870E-CREATOR WIFI");
        evidence(result);
        const std::string id = name;
        if (id == "pm-pending") assert(field(result, "pending").raw == "true");
        if (id == "pm-ready") assert(field(result, "pm_fallback_rows").raw == "1,3");
        if (id == "pm-positive") assert(field(result, "pm_294_bits").raw == "0x40533333");
        if (id == "cold") assert(field(result, "record_tail_index").raw == "166");
        if (id == "cold-alternate") assert(field(result, "cold_unpacker_entered").raw == "false");
        ++publicCases;
        auto wrong = text;
        wrong.replace(wrong.find("4130"), 4, "32902");
        assert(decodeBoardPanelCapture(wrong).error); ++publicCases;
        wrong = text;
        const std::string dmi = "ProArt X870E-CREATOR WIFI";
        wrong.replace(wrong.find(dmi), dmi.size(), "Other X870E board");
        assert(decodeBoardPanelCapture(wrong).error); ++publicCases;
        assert(simulateBoardPanelEdit(text, {{"selector", "1"}}).error); ++publicCases;
    }
}
}

int main() {
    const auto original = parse(file("docs/validation/r7-x870e-a-rea.json"));
    selectCases(original.at("selection"));
    cycleCases(original.at("cycle_observations"));
    reselect(original.at("reselection_observations"));
    transitions();
    calibration(original);
    malformed();
    publicEntry();
    std::cout << "X870E SMU reply and MP5 cold capture: " << accepted << " accepted, " << rejected
              << " expected decoder rejections, " << publicCases << " public-entry cases\n";
}
