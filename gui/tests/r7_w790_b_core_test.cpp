// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w790_b.h"
#include "bounded_json.h"

#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
const char *const names[] = {"vcore", "fivra"};
const char *const labels[] = {"label_8", "label_9"};
const char *const editors[] = {"lineEdit", "lineEdit_2"};
const char *const builds[] = {"linux-1506", "windows-1506"};
const std::string applyAction = "vcore-fivra-voltage-apply", refreshAction = "vcore-fivra-voltage-refresh";
unsigned direct = 0, rejected = 0, publicAccepted = 0, publicRejected = 0;
unsigned originalSlots = 0, events = 0, scales = 0, handoffs = 0, normalArguments = 0;

void expect(bool value, const std::string &message) {
    if (!value) throw std::runtime_error(message);
}
Json parse(const std::string &s) { return capture_json::Parser(s).parse(); }
Json number(unsigned value) { return parse(std::to_string(value)); }
std::string file(const std::string &name) {
    const std::string source = __FILE__;
    const std::string path = source.substr(0, source.find_last_of("/\\") + 1) + "../../" + name;
    std::ifstream input(path, std::ios::binary);
    expect(static_cast<bool>(input), "Missing " + path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
std::string fixture(const std::string &suffix) {
    return file("analysis/fixtures/r7-w790-b-voltage-" + suffix + ".json");
}

const BoardPanelField *find(const BoardPanelResult &r, const std::string &control) {
    for (const auto &item : r.fields) if (item.control == control) return &item;
    return nullptr;
}
const BoardPanelField &field(const BoardPanelResult &r, const std::string &control) {
    const auto *item = find(r, control);
    expect(item != nullptr, "Missing control " + control);
    return *item;
}
BoardPanelResult decode(const Json &inputs, bool apply, const Edits *overrides = nullptr,
                        const std::string &board = "w790") {
    BoardPanelResult r;
    r.board = board;
    r.action = apply ? applyAction : refreshAction;
    decodeR7W790B(inputs, r, overrides);
    expect(r.panel == "w790_mb" && !r.error, "Wrong motherboard window");
    ++direct;
    return r;
}
void bad(const Json &inputs, bool apply = true, const Edits *overrides = nullptr,
         const std::string &board = "w790") {
    try { decode(inputs, apply, overrides, board); }
    catch (const std::invalid_argument &) { ++rejected; return; }
    throw std::runtime_error("Accepted malformed voltage capture");
}

Json replyBytes(const std::string &hex) {
    expect(hex.size() == 8, "Incorrect original reply width");
    Json result = parse("[]");
    for (std::size_t i = 0; i < hex.size(); i += 2)
        result.items.push_back(number(16 * capture_json::hexDigit(hex[i]) + capture_json::hexDigit(hex[i + 1])));
    return result;
}
void sameEvents(const Json &actual, const Json &expected) {
    expect(actual.kind == Json::Array && actual.items.size() == expected.items.size(), "Event count");
    for (std::size_t i = 0; i < expected.items.size(); ++i) {
        const auto &a = actual.items[i], &b = expected.items[i];
        expect(a.kind == Json::Array && a.items.size() == b.items.size(), "Event width");
        for (std::size_t j = 0; j < b.items.size(); ++j)
            expect(a.items[j].kind == b.items[j].kind && a.items[j].text == b.items[j].text, "Event order or value");
        ++events;
    }
}
void originalCases(const Json &report) {
    const Json applyInput = parse(fixture("missing-reply")).at("inputs");
    for (const auto &row : report.at("cases").items) {
        const auto &in = row.at("input"), &observation = row.at("paired_observation");
        const bool apply = in.at("action").text == "apply";
        for (const char *build : builds) {
            auto sample = applyInput;
            sample.members["source_build"].text = build;
            if (!apply) sample.members.erase("edits");
            for (unsigned i = 0; i < 2; ++i) {
                const bool missing = in.has("stop_before_reply") && capture_json::uint(in.at("stop_before_reply"), 1) == i;
                sample.members["readbacks"].members[names[i]] = missing ? Json() : replyBytes(in.at("reply_hex").items[i].text);
                if (apply) sample.members["edits"].members[editors[i]] = in.at("edits").items[i];
            }
            const auto r = decode(sample, apply);
            expect(r.panelTextEdits.size() == (apply ? 2u : 0u), "Editor count");
            for (unsigned i = 0; i < 2; ++i) {
                expect(field(r, labels[i]).display == observation.at("labels").items[i].text, "Original label value");
                if (apply) expect(r.panelTextEdits[i].control == editors[i] &&
                                  r.panelTextEdits[i].value == in.at("edits").items[i].text, "Editor binding");
            }
            expect(field(r, "capture_state").display == observation.at("state").text &&
                   field(r, "vcore_fivra_ec_gate").display == observation.at("ec_gate").text, "Original capture endpoint");
            sameEvents(parse(field(r, "vcore_fivra_trace").raw), observation.at("events"));
            ++originalSlots;
        }
    }
    for (unsigned os = 0; os < 2; ++os) {
        for (const auto &probe : report.at("caller_handoffs").at(os ? "pe" : "elf").items) {
            const unsigned rail = capture_json::uint(probe.at("page"), 1);
            auto sample = applyInput;
            sample.members["source_build"].text = builds[os];
            sample.members["edits"].members.clear();
            auto edit = parse("\"\"");
            edit.text = probe.at("converted_input").text;
            sample.members["edits"].members[editors[rail]] = edit;
            const auto r = decode(sample, true);
            expect(field(r, editors[rail]).display == probe.at("writer_argument").text, "Original numeric caller argument");
            if (capture_json::uint(probe.at("converted_input"), 2801) > 1900) {
                expect(field(r, "capture_state").raw == editors[rail] && field(r, "capture_state").display == "caller_handoff",
                       "Cap-only probe entered writer");
                expect(!find(r, "pushButton") && !find(r, std::string(names[rail]) + "_write_grid") &&
                       !find(r, "vcore_fivra_ec_gate"), "Invented downstream effects");
            }
            ++handoffs;
        }
    }
}
void scaleDomain() {
    auto sample = parse(fixture("refresh")).at("inputs");
    for (const char *build : builds) {
        sample.members["source_build"].text = build;
        for (unsigned code = 0; code < 4096; ++code) {
            const unsigned codes[] = {code, 4095u - code};
            for (unsigned i = 0; i < 2; ++i) {
                auto &bytes = sample.members["readbacks"].members[names[i]].items;
                bytes[0] = number((code + i) & 255u);
                bytes[1] = number((code * 17u + i) & 255u);
                bytes[2] = number(codes[i] & 255u);
                bytes[3] = number(((code + 5u * i) & 15u) * 16u + codes[i] / 256u);
            }
            const auto r = decode(sample, false);
            for (unsigned i = 0; i < 2; ++i) {
                const unsigned expected = codes[i] == 0 ? 0u : 500u + (codes[i] - 1u) * 10u;
                expect(field(r, labels[i]).display == std::to_string(expected), "Twelve-bit readback");
                ++scales;
            }
        }
    }
}

void normalEditDomain() {
    auto sample = parse(fixture("apply")).at("inputs");
    sample.members.erase("include_trace");
    for (const char *build : builds) {
        sample.members["source_build"].text = build;
        for (unsigned millivolts = 1700; millivolts <= 1900; ++millivolts) {
            const unsigned requested[] = {millivolts, 3600u - millivolts};
            for (unsigned i = 0; i < 2; ++i)
                sample.members["edits"].members[editors[i]].text = std::to_string(requested[i]);
            const auto r = decode(sample, true);
            for (unsigned i = 0; i < 2; ++i) {
                expect(field(r, editors[i]).display == std::to_string(requested[i]) &&
                       field(r, std::string(names[i]) + "_write_grid").display == std::to_string(requested[i] / 10u - 49u),
                       "Normal caller argument and rounded write grid");
                ++normalArguments;
            }
            expect(field(r, "label_8").display == "1770" && field(r, "label_9").display == "1830",
                   "Readback coupled to edited voltage");
        }
    }
}

void validation() {
    const auto base = parse(fixture("apply")).at("inputs");
    for (const auto &replacement : std::map<std::string, std::string>{
        {"source_build", "\"windows\""}, {"edits", "[]"}, {"readbacks", "{}"},
        {"include_trace", "1"}, {"prior_labels", "{\"label_8\":0}"}, {"address", "190"}}) {
        auto v = base;
        v.members[replacement.first] = parse(replacement.second);
        bad(v);
    }
    for (const char *reply : {"false", "[0]", "[0,0,0]", "[0,0,0,0,0]", "[0,0,0,256]",
                              "[-1,0,0,0]", "[0,0,1.5,0]", "[0,0,\"0\",0]"}) {
        auto v = base;
        v.members["readbacks"].members["fivra"] = parse(reply);
        bad(v);
    }
    for (const char *name : {"faon", "ehv", "label_8"}) {
        auto v = base;
        v.members["readbacks"].members[name] = parse("null");
        bad(v);
    }
    for (const char *name : {"lineEdit_3", "lineEdit_5", "LineEdit", "vcore"}) {
        auto v = base;
        v.members["edits"].members[name] = parse("\"1800\"");
        bad(v);
        const Edits wrong{{name, "1800"}};
        bad(base, true, &wrong);
    }
    auto v = base;
    v.members["edits"].members["lineEdit"] = parse("1800");
    bad(v);
    v = base;
    v.members["prior_labels"] = parse(R"({"label_10":"wrong rail"})");
    bad(v);
    bad(base, false);
    bad(base, true, nullptr, "w890");
    v = base;
    v.members.erase("edits");
    bad(v);
    const Edits empty, large{{"lineEdit", std::string(BoardPanelCaptureMaxBytes + 1, '1')}};
    bad(v, false, &empty);
    bad(base, true, &large);
    for (const char *entry : {"0", "-1", " ", "4294967296", "bad"}) {
        const Edits edit{{"lineEdit", entry}};
        const auto r = decode(base, true, &edit);
        expect(field(r, "lineEdit").display == "0" && field(r, "capture_state").display == "caller_handoff" &&
               !find(r, "lineEdit_2"), "Nonempty conversion and first caller cutoff");
    }
}

void publicExamples() {
    const auto apply = fixture("apply");
    const auto r = decodeBoardPanelCapture(apply);
    expect(!r.error && r.panel == "w790_mb" && r.panelTextEdits.size() == 2 &&
           field(r, "lineEdit").display == "1800" && field(r, "lineEdit_2").display == "1819" &&
           field(r, "vcore_write_grid").raw == "01008320" && field(r, "fivra_write_grid").display == "132" &&
           field(r, "label_8").raw == "a15b8020" && field(r, "label_8").display == "1770" &&
           field(r, "label_9").display == "1830" && field(r, "pushButton").display == "Applied!", "Public Apply");
    ++publicAccepted;
    const auto edited = simulateBoardPanelEdit(apply, {{"lineEdit", ""}, {"lineEdit_2", "+01829"}});
    expect(!edited.error && !find(edited, "lineEdit") && edited.panelTextEdits[0].value.empty() &&
           field(edited, "lineEdit_2").raw == "+01829" && field(edited, "lineEdit_2").display == "1829" &&
           field(edited, "fivra_write_grid").raw == "01008520" &&
           field(edited, "label_8").display == "1770" && field(edited, "label_9").display == "1830", "Public edit");
    ++publicAccepted;
    const auto refresh = fixture("refresh");
    const auto fresh = decodeBoardPanelCapture(refresh);
    expect(!fresh.error && fresh.panelTextEdits.empty() && !find(fresh, "pushButton") &&
           field(fresh, "label_8").display == "1800" && field(fresh, "label_9").display == "1790", "Public refresh");
    ++publicAccepted;
    const auto cut = decodeBoardPanelCapture(fixture("missing-reply"));
    expect(!cut.error && field(cut, "capture_state").raw == "fivra" && field(cut, "pushButton").display == "Applied!" &&
           field(cut, "label_8").display == "previous VCore" && field(cut, "label_9").display == "previous FIVRA",
           "Public truncated capture");
    ++publicAccepted;
    const auto boundary = decodeBoardPanelCapture(fixture("caller-limit"));
    expect(!boundary.error && field(boundary, "lineEdit_2").display == "2800" && !find(boundary, "pushButton") &&
           field(boundary, "capture_state").display == "caller_handoff", "Public Windows caller");
    ++publicAccepted;
    std::string wrongBoard = apply, wrongVendor = apply, wrongGnr = apply;
    wrongBoard.replace(wrongBoard.find("\"w790\""), 6, "\"w890\"");
    wrongVendor.replace(wrongVendor.find("32902"), 5, "4130");
    wrongGnr.replace(wrongGnr.find("false"), 5, "true");
    for (const auto &badResult : {decodeBoardPanelCapture(wrongBoard), decodeBoardPanelCapture(wrongVendor),
         decodeBoardPanelCapture(wrongGnr), simulateBoardPanelEdit(apply, {{"lineEdit_3", "1020"}}),
         simulateBoardPanelEdit(refresh, {{"lineEdit", "1800"}})}) {
        expect(badResult.error != 0 && badResult.fields.empty() && badResult.panelTextEdits.empty(), "Public rejection");
        ++publicRejected;
    }
}

// Batch projection for comparing completed original slots and scale digests.
int compareStream() {
    std::string line;
    while (std::getline(std::cin, line)) {
        const auto r = decodeBoardPanelCapture(line);
        expect(!r.error && field(r, "capture_state").display == "returned", "Incomplete voltage capture in comparison");
        const auto *trace = find(r, "vcore_fivra_trace");
        std::cout << field(r, "label_8").display << '\t' << field(r, "label_9").display << '\t'
                  << field(r, "vcore_fivra_ec_gate").display << '\t' << (trace ? trace->raw : "[]") << '\n';
    }
    return 0;
}
}

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--compare-stream") return compareStream();
        expect(argc == 1, "Unexpected W790 VCore/FIVRA test option");
        const std::string original = file("docs/validation/r7-w790-b-rea.json");
        originalCases(octool::core::capture_json::Parser(original, 262144, 32768).parse());
        scaleDomain();
        normalEditDomain();
        validation();
        publicExamples();
        std::cout << "direct_accepted=" << direct << " direct_rejected=" << rejected
                  << " public_accepted=" << publicAccepted << " public_rejected=" << publicRejected
                  << " original_slots=" << originalSlots << " original_events=" << events
                  << " caller_arguments=" << handoffs << " scaled_labels=" << scales
                  << " normal_arguments=" << normalArguments << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
