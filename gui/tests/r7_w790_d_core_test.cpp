// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w790_d.h"
#include "bounded_json.h"

#include <array>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
const char *const builds[] = {"linux-1506", "windows-1506"};
unsigned direct = 0, rejected = 0, slots = 0, events = 0, partials = 0;
unsigned publicAccepted = 0, publicRejected = 0;

void expect(bool condition, const std::string &reason) {
    if (!condition) throw std::runtime_error(reason);
}
std::string file(const std::string &relative) {
    const std::string source = __FILE__;
    const auto path = source.substr(0, source.find_last_of("/\\") + 1) + "../../" + relative;
    std::ifstream input(path, std::ios::binary);
    expect(input.good(), "Cannot open " + path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
std::string fixture(const char *name) {
    return file(std::string("analysis/fixtures/r7-w790-d-bclk-") + name + ".json");
}
Json parse(const std::string &text) { return capture_json::Parser(text).parse(); }
const BoardPanelField &field(const BoardPanelResult &r, const std::string &name) {
    for (const auto &f : r.fields) if (f.control == name) return f;
    throw std::runtime_error("Missing W790 BCLK field " + name);
}
std::vector<BoardPanelField> trace(const BoardPanelResult &r) {
    std::vector<BoardPanelField> out;
    for (const auto &f : r.fields) if (f.control == "bclk_event") out.push_back(f);
    return out;
}
BoardPanelResult decode(const Json &input, bool apply, const Edits *edits = nullptr) {
    BoardPanelResult r;
    r.board = "w790";
    r.action = apply ? "mb-bclk-apply" : "mb-bclk-refresh";
    decodeR7W790D(input, r, edits);
    expect(!r.error && r.panel == "w790_mb", "Wrong W790 clock panel");
    ++direct;
    return r;
}
void reject(const Json &input, bool apply, const Edits *edits = nullptr) {
    try { decode(input, apply, edits); }
    catch (const std::invalid_argument &) { ++rejected; return; }
    throw std::runtime_error("Malformed W790 BCLK input was accepted");
}

// The archive records integer + fraction word. Product input is the separate
// byte stream for each original getter, with the integer tail in the last byte.
Json bytes(const Json &divider) {
    const auto word = capture_json::word(divider.at("fraction_word"));
    Json values = parse("[]");
    for (unsigned shift : {24u, 16u, 8u, 0u})
        values.items.push_back(parse(std::to_string((word >> shift) & 255u)));
    values.items.push_back(divider.at("integer"));
    return values;
}
double decimal(const std::string &s) {
    char *end = nullptr;
    const double result = std::strtod(s.c_str(), &end);
    expect(end != s.c_str() && *end == '\0', "Invalid event argument " + s);
    return result;
}
void argument(const std::string &actual, const Json &expected) {
    if (expected.kind == Json::Number) expect(decimal(actual) == decimal(expected.text), "Different numeric argument");
    else expect(expected.kind == Json::String && actual == expected.text, "Different text argument");
}
void compare(const BoardPanelResult &r, const Json &observed) {
    const auto found = trace(r);
    const auto &wanted = observed.at("events").items;
    expect(found.size() == wanted.size(), "Different number of BCLK events");
    for (std::size_t i = 0; i < found.size(); ++i) {
        const auto &row = wanted[i].items;
        expect(!row.empty() && row.size() <= 3 && found[i].label == row[0].text, "Different event order");
        if (row.size() > 1) argument(found[i].raw, row[1]);
        else expect(found[i].raw.empty(), "Unexpected first event argument");
        if (row.size() > 2) argument(found[i].display, row[2]);
        else expect(found[i].display.empty(), "Unexpected second event argument");
        ++events;
    }
    for (const char *name : {"d1_5", "d1_6"})
        expect(field(r, name).display == observed.at("form_on_return").at(name).text, "Different editor on slot return");
    expect(field(r, "capture_state").display == "returned", "Expected a complete original slot");
    ++slots;
}
void originalWitnesses() {
    const auto report = parse(file("docs/validation/r7-w790-d-rea.json"));
    const auto &witnesses = report.at("paired_witness_traces");
    for (const auto &scenario : report.at("cases").items) {
        const auto found = witnesses.members.find(scenario.at("id").text);
        if (found == witnesses.members.end()) continue;
        for (const char *build : builds) {
            auto input = parse(fixture("apply")).at("inputs");
            input.members["source_build"].text = build;
            input.members["include_trace"] = parse("true");
            auto &form = input.members["edits"];
            form.members["d1_5"] = scenario.at("edits").items[0];
            form.members["d1_6"] = scenario.at("edits").items[1];
            const auto &actions = scenario.at("actions").items;
            expect(actions.size() == found->second.items.size(), "Original witness has incomplete actions");
            for (std::size_t i = 0; i < actions.size(); ++i) {
                const auto &method = actions[i].items;
                const auto &sample = report.at("samples").members.at(method[1].text);
                input.members["fd1"] = bytes(sample.at("CLK1"));
                input.members["fd0"] = bytes(sample.at("CLK0"));
                const auto r = decode(input, method[0].text == "apply");
                compare(r, found->second.items[i]);
                form.members["d1_5"].text = field(r, "d1_5").display;
                form.members["d1_6"].text = field(r, "d1_6").display;
            }
        }
    }
    expect(slots == 16 && events > 0, "Missing paired original witnesses");
}
void missingReplies() {
    for (const char *build : builds) {
        for (bool apply : {false, true}) {
            for (unsigned mask = 0; mask < 4; ++mask) {
                auto input = parse(fixture("pending")).at("inputs");
                input.members["source_build"].text = build;
                input.members["fd1"] = mask & 1u ? parse("[12,0,0,0,99]") : Json();
                input.members["fd0"] = mask & 2u ? parse("[6,67,33,15,100]") : Json();
                const auto r = decode(input, apply);
                expect(field(r, "d1_5").display == (!apply && (mask & 1u) ? "100.251" : "100.125"), "CLK1 prefix");
                expect(field(r, "d1_6").display == (!apply && mask == 3 ? "99.6101" : "99.875"), "CLK0 prefix");
                expect(r.panelTextEdits.size() == (apply ? 2u : 0u), "Editability of clock action");
                const std::string stateControl = "capture_state";
                const auto &state = field(r, stateControl);
                if (mask != 3) {
                    const char *pending = mask & 1u ? "CLK0" : "CLK1";
                    expect(state.display == "awaiting_capture" && state.raw == pending, "Missing clock endpoint");
                    const auto seen = trace(r);
                    expect(seen.back().label == "await_capture" && seen.back().raw == pending, "Missing clock trace");
                    if (apply) {
                        expect(field(r, "clk1_requests").raw.empty() && field(r, "clk0_requests").raw.empty() &&
                               field(r, "bclk_delay_us").display == "0", "Setter before both captures arrived");
                        expect(field(r, "pushButton_7").display == "Awaiting capture", "Pending button state");
                    }
                    ++partials;
                } else expect(state.display == "returned", "Complete clock capture");
            }
        }
    }
}
void validation() {
    const auto original = parse(fixture("apply")).at("inputs");
    for (const char *key : {"fd1", "fd0"}) {
        for (const char *bad : {"[]", "[0,0,0,100]", "[0,0,0,0,100,0]", "[0,0,256,0,100]",
                                "[1.5,0,0,0,100]", "[-1,0,0,0,99]", "[0,0,0,0,0]", "false"}) {
            auto input = original;
            input.members[key] = parse(bad);
            reject(input, true);
        }
    }
    for (const char *key : {"source_build", "edits", "fd0", "fd1"}) {
        auto input = original;
        input.members.erase(key);
        reject(input, true);
    }
    for (const char *control : {"d1_5", "d1_6"}) {
        for (const char *bad : {"99MHz", "97.99", "102.01", "NaN", "inf", "  "}) {
            const Edits change{{control, bad}};
            reject(original, true, &change);
        }
    }
    const Edits emptyFirst{{"d1_5", ""}}, unknown{{"lineEdit", "100"}}, longText{{"d1_6", std::string(65537, '0')}};
    reject(original, true, &emptyFirst);
    reject(original, true, &unknown);
    reject(original, true, &longText);
    reject(original, false, &emptyFirst);
    auto input = original;
    input.members["source_build"].text = "other";
    reject(input, true);
    input = original;
    input.members["include_trace"] = parse("1");
    reject(input, true);
    input = original;
    input.members["register"] = parse("1");
    reject(input, true);
    input = original;
    input.members["edits"].members["d1_5"] = parse("100");
    reject(input, true);
    input = original;
    input.members["edits"].members.erase("d1_6");
    reject(input, true);
    input = original;
    input.members["fd1"] = parse("[0,0,0,0,70]");
    reject(input, true);
    auto changed = decode(original, true);
    expect(field(changed, "bclk_delay_us").display == "60000" && trace(changed).empty(), "Retry after invalid inputs");
    input = original;
    input.members["fd0"] = parse("[0,0,0,0,0]");
    expect(field(decode(input, false), "d1_6").display == "inf", "Original display for a zero divider");
    const Edits blankSecond{{"d1_6", ""}};
    expect(field(decode(input, true, &blankSecond), "clk0_requests").display == "0", "Blank CLK0 has no request");
}
std::string replace(std::string input, const std::string &from, const std::string &to) {
    const auto at = input.find(from);
    expect(at != input.npos, "Missing fixture key");
    return input.replace(at, from.size(), to);
}
void publicExamples() {
    const auto apply = fixture("apply"), refresh = fixture("refresh");
    const auto initial = decodeBoardPanelCapture(apply);
    expect(!initial.error && initial.panel == "w790_mb" && field(initial, "pushButton_7").label == "Apply BCLK" &&
           field(initial, "clk1_requests").display == "4" && field(initial, "clk0_requests").display == "4" &&
           field(initial, "bclk_delay_us").display == "60000", "Public Apply fixture");
    ++publicAccepted;
    for (const auto &r : {decodeBoardPanelCapture(refresh),
                          decodeBoardPanelCapture(replace(refresh, "mb-bclk-refresh", "clocks-refresh")),
                          decodeBoardPanelCapture(replace(refresh, "32902", "6900"))}) {
        expect(!r.error && r.panelTextEdits.empty() && field(r, "d1_5").display == "100.251" &&
               field(r, "d1_6").display == "99.6101", "Public refresh and original W790 selector");
        ++publicAccepted;
    }
    const auto pending = decodeBoardPanelCapture(fixture("pending"));
    expect(!pending.error && field(pending, "capture_state").raw == "CLK0" &&
           field(pending, "d1_6").display == "99.875", "Public partial capture");
    ++publicAccepted;
    const auto changed = simulateBoardPanelEdit(apply, {{"d1_5", "100"}, {"d1_6", ""}});
    expect(!changed.error && changed.panelTextEdits.size() == 2 && changed.panelTextEdits[0].control == "d1_5" &&
           changed.panelTextEdits[1].control == "d1_6" && changed.panelTextEdits[0].value == "100" &&
           changed.panelTextEdits[1].value.empty() && field(changed, "clk1_requests").display == "0" &&
           field(changed, "clk0_requests").display == "0", "Public named editor override");
    ++publicAccepted;
    for (const auto &r : {simulateBoardPanelEdit(refresh, {{"d1_5", "100"}}),
                          simulateBoardPanelEdit(apply, {{"d1_5", "110"}}),
                          simulateBoardPanelEdit(apply, {{"register", "0"}}),
                          decodeBoardPanelCapture(replace(apply, "32902", "4130")),
                          decodeBoardPanelCapture(replace(apply, "false", "true")),
                          decodeBoardPanelCapture(replace(apply, "\"w790\"", "\"w890\"")),
                          decodeBoardPanelCapture(apply.substr(0, apply.size() / 2))}) {
        expect(r.error && r.fields.empty() && r.panelTextEdits.empty(), "Public malformed capture published fields");
        ++publicRejected;
    }
    const auto retried = decodeBoardPanelCapture(apply);
    expect(!retried.error && field(retried, "clk1_requests").raw == field(initial, "clk1_requests").raw,
           "Reopening an earlier capture changed its simulated requests");
    ++publicAccepted;
}
void compareOriginalFile(const char *path) {
    std::ifstream input(path, std::ios::binary);
    expect(input.good(), "Missing independent original JSONL");
    std::string line;
    while (std::getline(input, line)) {
        const auto record = parse(line);
        const auto &capture = record.at("capture");
        const bool apply = capture.at("action").text == "mb-bclk-apply";
        expect(apply || capture.at("action").text == "mb-bclk-refresh", "Unknown original action");
        compare(decode(capture.at("inputs"), apply), record.at("original"));
    }
    expect(input.eof() && slots > 0, "Incomplete original JSONL");
}
}

int main(int argc, char **argv) {
    try {
        if (argc == 3 && std::string(argv[1]) == "--original-jsonl") {
            compareOriginalFile(argv[2]);
            std::cout << "fresh_original_actions=" << slots << " fresh_original_events=" << events << '\n';
            return 0;
        }
        const bool directOnly = argc == 2 && std::string(argv[1]) == "--direct";
        expect(argc == 1 || directOnly, "Unexpected W790 BCLK test option");
        originalWitnesses();
        missingReplies();
        validation();
        if (!directOnly) publicExamples();
        std::cout << "direct_accepted=" << direct << " direct_rejected=" << rejected
                  << " archived_witness_actions=" << slots << " archived_events=" << events
                  << " missing_reply_prefixes=" << partials << " public_accepted=" << publicAccepted
                  << " public_rejected=" << publicRejected << '\n';
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
