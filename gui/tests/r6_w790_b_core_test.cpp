// SPDX-License-Identifier: GPL-2.0-only
#include "r6_w790_b.h"
#include "bounded_json.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace octool::core;
namespace {
using capture_json::Json;
using Edits = std::map<std::string, std::string>;

unsigned accepted = 0, rejected = 0;

void expect(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}

Json parse(const std::string &value) { return capture_json::Parser(value).parse(); }

Json input(bool windows, bool apply) {
    auto in = parse(R"({"source_build":"linux-1506","prior_label":"old MC_VCCD","include_trace":true,
        "device":{"address":196,"initial_page":47,"page_words":[[4369,5120,4660],[21845,5248,43981]]}})");
    if (windows) in.members["source_build"].text = "windows-1506";
    if (apply) in.members["edits"] = parse(R"({"lineEdit_5":"1211"})");
    return in;
}

BoardPanelResult decode(const Json &in, bool apply, const Edits *overrides = nullptr,
                        const std::string &board = "w790") {
    BoardPanelResult result;
    result.board = board;
    result.action = apply ? "mc-vccd-apply" : "mc-vccd-refresh";
    decodeR6W790B(in, result, overrides);
    expect(result.panel == "w790_mb", "incorrect W790 panel");
    ++accepted;
    return result;
}

const BoardPanelField &field(const BoardPanelResult &r, const char *key) {
    for (const auto &entry : r.fields) if (entry.control == key) return entry;
    throw std::runtime_error("W790 field missing: " + std::string(key));
}

bool hasNotice(const BoardPanelResult &r) {
    for (const auto &row : r.fields) if (row.control == "pushButton") return row.display == "Applied!";
    return false;
}

void examples(bool windows) {
    auto in = input(windows, false);
    in.members["include_trace"].text = "false";
    for (unsigned code = 0; code <= 1023; ++code) {
        // All ten-bit codes also carry changing unused low bits.
        in.members["device"].members["page_words"].items[0].items[1] = parse(std::to_string((code << 6) | (code % 64)));
        const auto r = decode(in, false);
        expect(field(r, "label_12").display == std::to_string(1100 + code + code / 4), "incorrect refreshed millivolts");
        expect(field(r, "mc_vccd_io").display == "[1,1,0]" && r.panelTextEdits.empty() && !hasNotice(r),
               "standalone refresh shows Apply activity");
    }
    in = input(windows, true);
    for (int delta = -20; delta <= 20; ++delta) {
        const int count = (std::abs(delta) + 9) / 10;
        const Edits edit{{"lineEdit_5", std::to_string(1200 + delta)}};
        const auto r = decode(in, true, &edit);
        expect(r.panelTextEdits.size() == 1 && r.panelTextEdits[0].value == edit.at("lineEdit_5"), "override lost");
        expect(field(r, "label_12").display == std::to_string(1200 + (delta < 0 ? -10 : 10) * count),
               "step must cross an off-grid target");
        expect(field(r, "mc_vccd_steps").display == std::to_string(count) &&
               field(r, "mc_vccd_state").display == "returned" && hasNotice(r), "unexpected final Apply state");
    }
    for (unsigned index = 0; index < 4; ++index) {
        for (unsigned bytes = 0; bytes < 2; ++bytes) {
            auto cut = in;
            cut.members["device"].members["short_at"] = parse(std::to_string(index));
            cut.members["device"].members["prefix_bytes"] = parse(std::to_string(bytes));
            const auto r = decode(cut, true);
            expect(field(r, "label_12").display == "old MC_VCCD" && (index == 3) == hasNotice(r), "short read ordering");
            expect(field(r, "mc_vccd_state").display == (bytes ? "missing_high_byte" : "missing_word"), "short word status");
            expect(field(r, "mc_vccd_gate").display == "0", "EC restored past a truncated recording");
            const auto words = parse(field(r, "mc_vccd_words").raw);
            expect(words.items.size() == index + 1, "wrong short read index");
            const auto &last = words.items.back();
            expect(last.items[4].items.size() == bytes && last.items[3].text == (windows ? "1" : (bytes ? "6" : "5")),
                   "wrong ready word byte / original EC bank prefix");
        }
    }
    for (const auto &target : {std::string("2147483647"), std::string("2147483648"), std::string("4294967295")}) {
        auto lim = in;
        lim.members["step_limit"] = parse("2");
        lim.members["edits"].members["lineEdit_5"].text = target;
        const auto r = decode(lim, true);
        const bool up = windows || target == "2147483647";
        expect(field(r, "mc_vccd_steps").raw == (up ? "[1210,1220]" : "[1190,1180]") &&
               field(r, "mc_vccd_state").display == "step_observation_limit" && !hasNotice(r), "unsigned target ABI");
    }
    in.members["device"].members["reject_write"] = parse("[2,5]");
    const auto refused = decode(in, true);
    expect(hasNotice(refused) && field(refused, "label_12").display == "1200" &&
           field(refused, "mc_vccd_steps").raw == "[1210,1220]", "device refusal changed open-loop steps");

    auto wrap = input(windows, true);
    wrap.members["edits"].members["lineEdit_5"].text = "1099";
    wrap.members["device"].members["page_words"].items[0].items[1] = parse("0");
    const auto wrapped = decode(wrap, true);
    expect(field(wrapped, "label_12").display == "2370" && field(wrapped, "mc_vccd_steps").raw == "[1090]",
           "lower bound wrap");
}

void expectInvalid(const Json &in, bool apply, const Edits *overrides = nullptr, const std::string &board = "w790") {
    try {
        decode(in, apply, overrides, board);
    } catch (const std::invalid_argument &) {
        ++rejected;
        return;
    }
    throw std::runtime_error("accepted a malformed or cross-board MC_VCCD capture");
}

void badInputs() {
    const auto base = input(false, true);
    const std::map<std::string, std::string> devices{{"address", "190"}, {"initial_page", "1"},
        {"page_words", "[[0,0,0],[0,65536,0]]"}, {"reject_select", "[1,1]"}, {"reject_write", "[false]"},
        {"short_at", "-1"}, {"prefix_bytes", "1"}};
    for (const auto &kv : devices) {
        auto v = base;
        v.members["device"].members[kv.first] = parse(kv.second);
        expectInvalid(v, true);
    }
    auto cut = base;
    cut.members["device"].members["short_at"] = parse("0");
    cut.members["device"].members["prefix_bytes"] = parse("2");
    expectInvalid(cut, true);
    auto limit = base;
    limit.members["step_limit"] = parse("4097");
    expectInvalid(limit, true);
    auto trace = base;
    trace.members["include_trace"] = parse("1");
    expectInvalid(trace, true);
    auto source = base;
    source.members["source_build"].text = "linux";
    expectInvalid(source, true);
    auto edit = base;
    edit.members["edits"].members["lineEdit_4"] = parse("\"1200\"");
    expectInvalid(edit, true);
    const Edits alien{{"lineEdit_6", "1215"}};
    expectInvalid(base, true, &alien);
    expectInvalid(input(false, false), false, &alien);
    expectInvalid(base, false);
    expectInvalid(base, true, nullptr, "w890");
}
}

int main(int argc, char **argv) {
    try {
        if (argc == 3 && std::string(argv[1]) == "--capture") {
            std::ifstream file(argv[2], std::ios::binary);
            expect(file.good(), "unreadable capture");
            const std::string payload((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            const Json data = parse(payload);
            const bool apply = data.at("action").text == "mc-vccd-apply";
            expect(apply || data.at("action").text == "mc-vccd-refresh", "unknown test input action");
            const auto result = decode(data.at("inputs"), apply, nullptr, data.at("board").text);
            // The comparison harness uses deterministic captures without tabs or newlines in labels.
            for (const auto &f : result.fields) std::cout << f.control << '\t' << f.raw << '\t' << f.display << '\n';
            return 0;
        }
        expect(argc == 1, "unexpected test arguments");
        examples(false);
        examples(true);
        badInputs();
        std::cout << accepted << " accepted captures and " << rejected << " expected rejections\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
