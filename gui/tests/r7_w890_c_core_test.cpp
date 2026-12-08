// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_w890_c.h"

#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
using capture_json::uint;
using Edits = std::map<std::string, std::string>;
const std::array<const char *, 4> names{{"vcore", "fivra", "faon", "ehv"}};
const std::array<const char *, 4> editors{{"lineEdit_12", "lineEdit_13", "lineEdit_20", "lineEdit_21"}};
const std::array<const char *, 4> labels{{"label_24", "label_25", "label_44", "label_45"}};
const std::array<unsigned, 4> setters{{7, 8, 11, 12}};
const std::array<const char *, 2> builds{{"linux-1506", "windows-1506"}};
unsigned sourceRows = 0, getterValues = 0, writerValues = 0, scaledValues = 0, directRejected = 0;
unsigned tableWrites = 0, labelChecks = 0, thresholdLabels = 0, publicAccepted = 0, publicRejected = 0;

void expect(bool ok, const std::string &message) {
    if (!ok) throw std::runtime_error(message);
}
std::string file(const std::string &name) {
    const std::string own = __FILE__;
    const auto path = own.substr(0, own.find_last_of("/\\") + 1) + "../../" + name;
    std::ifstream in(path.c_str(), std::ios::binary);
    expect(in.is_open(), "Could not open " + path);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
std::string fixture(const char *name) {
    return file(std::string("analysis/fixtures/r7-w890-c-board-loadline-") + name + ".json");
}
Json parse(const std::string &value) { return capture_json::Parser(value, 262144, 32768).parse(); }
Json string(const std::string &value) { Json j; j.kind = Json::String; j.text = value; return j; }
Json number(unsigned value) { Json j; j.kind = Json::Number; j.text = std::to_string(value); return j; }

const BoardPanelField *find(const BoardPanelResult &result, const std::string &key) {
    for (const auto &f : result.fields)
        if (f.control == key) return &f;
    return nullptr;
}
const BoardPanelField &field(const BoardPanelResult &result, const std::string &key) {
    const auto *f = find(result, key);
    expect(f != nullptr, "Missing " + key);
    return *f;
}
BoardPanelResult decode(const Json &inputs, bool apply, const Edits *overrides = nullptr) {
    BoardPanelResult result;
    result.board = "w890";
    result.pciVendor = 0x8086;
    result.action = apply ? "board-loadline-apply" : "board-loadline-refresh";
    decodeR7W890C(inputs, result, overrides);
    expect(!result.error && result.panel == "w890_mb", "Wrong W890 window");
    return result;
}
void rejected(const Json &in, bool apply, const Edits *overrides = nullptr) {
    try { decode(in, apply, overrides); }
    catch (const std::invalid_argument &) { ++directRejected; return; }
    throw std::runtime_error("Accepted invalid W890 load-line input");
}

// Convert the replay's fixture layout to the branch-specific public schema.
// Unused original replies (including the GNR A0 CD reply) are never supplied.
Json inputsFor(const Json &in, const char *build) {
    Json out = parse("{}"), edits = parse("{}"), second = parse("{}"), readbacks = parse("{}"), prior = parse("{}");
    const bool gnr = in.at("gnr").text == "true";
    out.members["source_build"] = string(build);
    out.members["controller_gnr"] = in.at("gnr");
    out.members["b4_probe_status"] = number(in.at("alternate").text == "true" ? 0x40 : 0xe1);
    for (std::size_t i = 0; i < names.size(); ++i) {
        Json row = parse("{}");
        const unsigned raw = uint(in.at("raw").items.at(i), 65535);
        if (i || !gnr) {
            const unsigned header = uint(in.at("headers").items.at(i), 65535);
            auto reply = parse("[]");
            reply.items = {number(header & 255u), number(header >> 8), number(raw & 255u), number(raw >> 8)};
            row.members["cd_reply"] = reply;
        }
        if (i == 0 && (gnr || raw <= 10)) row.members["word28"] = in.at("word28");
        readbacks.members[names[i]] = row;
        edits.members[editors[i]] = in.at("edits").items.at(i);
        if (in.has("second_edits")) second.members[editors[i]] = in.at("second_edits").items.at(i);
        prior.members[labels[i]] = in.has("prior") ? in.at("prior").items.at(i) : string(std::string("prior-") + labels[i]);
    }
    if (in.at("action").text == "apply") out.members["edits"] = edits;
    if (!second.members.empty()) out.members["second_edits"] = second;
    if (in.has("cut_ocp")) out.members["before_final_ocp_return"] = in.at("cut_ocp");
    if (in.has("cut_after_setters")) out.members["after_qt_setters"] = in.at("cut_after_setters");
    out.members["prior_labels"] = prior;
    out.members["readbacks"] = readbacks;
    return out;
}

unsigned hexByte(const std::string &wire, std::size_t pos) {
    const unsigned high = capture_json::hexDigit(wire.at(pos)), low = capture_json::hexDigit(wire.at(pos + 1));
    expect(high < 16 && low < 16, "Invalid original hex byte");
    return 16u * high + low;
}
std::string route(unsigned address, unsigned page) {
    const char hex[] = "0123456789abcdef";
    return std::string("0x") + hex[address >> 4] + hex[address & 15u] + " page " + std::to_string(page);
}
void compareOriginal(const Json &in, const Json &observation, const char *build) {
    const bool apply = in.at("action").text == "apply", gnr = in.at("gnr").text == "true";
    const auto result = decode(inputsFor(in, build), apply);
    const auto &notice = observation.at("notice").items;
    expect(result.panelTextEdits.size() == (apply ? 4u : 0u), "Wrong editor count");
    const auto *button = find(result, "pushButton_2");
    expect((button != nullptr) == !notice.empty(), "Original secondary Apply notice");
    if (button) expect(button->label == notice.at(0).text && button->display == notice.at(1).text &&
                       button < &result.fields.back(), "Original notice title, text or position");
    const auto &returns = observation.at("returns").items;
    const auto &displayed = observation.at("displayed").items;
    std::string staged;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const std::string labelControl = labels[i];
        const auto &label = field(result, labelControl);
        const auto &primary = (i == 0 && gnr) ? in.at("word28") : in.at("raw").items.at(i);
        const bool published = setters[i] <= uint(observation.at("setters"), 19);
        expect(label.raw == (published ? primary.text : "") && label.display == displayed.at(i).text, "Original " + label.control);
        if (apply) {
            const auto &first = in.at("edits").items.at(i).text;
            const auto &effective = in.has("second_edits") ? in.at("second_edits").items.at(i).text : first;
            expect(result.panelTextEdits[i].control == editors[i] && result.panelTextEdits[i].value == effective,
                   "Last observed original editor text");
            if (first != effective)
                expect(field(result, std::string(names[i]) + "_first_edit").raw == first, "First edit observation");
        }
        if (i) staged += ' ';
        staged += returns.at(i).text;
        ++labelChecks;
    }
    expect(field(result, "staged_levels").display == staged && field(result, "qt_setters").display == observation.at("setters").text &&
           field(result, "outcome").display == observation.at("boundary").text, "Original getter and publication boundary");
    std::array<std::string, 4> routes;
    std::array<bool, 4> requested{};
    for (const auto &request : observation.at("requested").items) {
        const auto i = uint(request.items.at(0), 3);
        requested[i] = true;
        const auto &raw = in.has("second_edits") ? in.at("second_edits") : in.at("edits");
        const std::string editor = editors[i];
        const auto &edit = field(result, editor);
        expect(edit.raw == raw.items.at(i).text && edit.display == request.items.at(1).text, "Original parsed edit");
    }
    for (std::size_t i = 0; i < names.size(); ++i)
        expect((find(result, editors[i]) != nullptr) == requested[i], "Unrequested load-line write");

    std::string a0LastGate;
    for (const auto &exchange : observation.at("exchanges").items) {
        const auto &event = exchange.items;
        const auto i = uint(event.at(1), 3);
        const auto &op = event.at(2).text;
        if (op == "page") { routes[i] = route(uint(event.at(3), 255), uint(event.at(4), 1)); continue; }
        if (op == "gate") {
            if (i == 0 && event.at(0).text == "read") a0LastGate = event.at(3).text;
            continue;
        }
        const std::string key(names[i]);
        const bool write = event.at(0).text == "apply";
        if (write && op == "block" && event.at(5).text == "00000000") continue;
        if (!write && op == "block") continue; // Fixed reply selection/cleanup has no public input.
        const bool secondary = !write && i == 0 && !gnr && op == "read_word";
        std::string id, raw, display;
        if (write) {
            id = op == "word" ? key + "_word28_write" : key + "_cd_write";
            raw = field(result, editors[i]).display;
            if (op == "word") display = event.at(5).text;
            else {
                const auto &wire = event.at(5).text;
                expect(wire.size() == 8 && wire.substr(0, 4) == "0107", "Original ordinary CD word");
                display = std::to_string(hexByte(wire, 4) + 256u * hexByte(wire, 6));
            }
            ++writerValues;
        } else if (op == "read_block") {
            id = key + "_cd_read";
            raw = event.at(5).text;
            display = in.at("raw").items.at(i).text;
            ++getterValues;
        } else {
            expect(op == "read_word", "Unexpected executable observation");
            id = secondary ? "vcore_secondary_word28" : key + "_word28_read";
            raw = event.at(5).text;
            display = secondary ? returns.at(i).text : raw;
            ++getterValues;
        }
        const auto &f = field(result, id);
        expect(f.raw == raw && f.display == display && f.label.find(routes[i]) != std::string::npos, "Original typed " + id);
        if (!write) {
            expect(&f < &field(result, labels[0]), "Reader follows first Qt label");
            if (button) expect(button < &f, "Independent read precedes the Apply notice");
        } else expect(button && &f < button, "Setter follows the Apply notice");
    }
    const auto *extra = find(result, "vcore_secondary_gate");
    const bool observedExtra = !gnr && uint(in.at("raw").items.at(0), 65535) <= 10;
    expect((extra != nullptr) == observedExtra, "Wrong A0 secondary gate branch");
    if (extra) expect(extra->raw == a0LastGate && extra->display == (a0LastGate == "2" ? "restored" : "closed"),
                      "A0 getter's gate at return");
    for (const auto &scaled : observation.at("scaled").items) {
        const auto i = uint(scaled.items.at(0), 3);
        const std::string slopeControl = std::string(names[i]) + "_cd_slope";
        const auto &f = field(result, slopeControl);
        expect(f.raw == in.at("raw").items.at(i).text && std::stod(f.display) == std::stod(scaled.items.at(1).text),
               "Original binary64 CD slope");
        ++scaledValues;
    }
    ++sourceRows;
}

void compareTables(const Json &report) {
    const auto &tables = report.at("ordinary_apply");
    for (const char *name : {"apply", "secondary"}) {
        auto in = parse(fixture(name)).at("inputs");
        const bool gnr = in.at("controller_gnr").text == "true";
        for (const char *build : builds) {
            in.members["source_build"] = string(build);
            for (unsigned level = 1; level <= 8; ++level) {
                Edits changes;
                for (const auto *editor : editors) changes[editor] = "+" + std::to_string(level);
                const auto r = decode(in, true, &changes);
                for (std::size_t i = 0; i < names.size(); ++i) {
                    const auto &values = i == 0 ? tables.at(gnr ? "a0_gnr_words" : "a0_non_gnr_cd_words") :
                                         tables.at(i == 1 ? "page1_words" : "page0_words");
                    const std::string id = std::string(names[i]) + (!i && !gnr ? "_cd_write" : "_word28_write");
                    const auto &w = field(r, id);
                    expect(w.raw == std::to_string(level) && w.display == values.items.at(level - 1).text, "Ordinary source table");
                    ++tableWrites;
                }
                if (!gnr) expect(std::stod(field(r, "vcore_requested_slope").display) ==
                                 std::stod(tables.at("a0_non_gnr_requested_slopes").items.at(level - 1).text),
                                 "Original A0 slope requested");
                expect(field(r, "staged_levels").display == (gnr ? "4 2 3 5" : "8 2 3 5"),
                       "Table edit changed the independent three CD replies or A0 word");
            }
        }
    }
}

void compareThresholds(const Json &report) {
    const auto &readback = report.at("readback");
    for (const auto &entry : report.at("inputs_and_observation_digests").items) {
        const auto &in = entry.at("input");
        const bool gnr = in.at("gnr").text == "true";
        for (const char *build : builds) {
            const auto r = decode(inputsFor(in, build), in.at("action").text == "apply");
            std::string levels;
            for (std::size_t i = 0; i < names.size(); ++i) {
                const bool word = i == 0 && gnr;
                const auto &floors = readback.at(word ? "a0_gnr_word28_inclusive_floors" : "cd_inclusive_floors");
                const unsigned raw = uint(word ? in.at("word28") : in.at("raw").items.at(i), 65535);
                unsigned below = 0;
                for (const auto &floor : floors.items)
                    if (raw < uint(floor, 65535)) ++below;
                unsigned level = 1 + below;
                if (i == 0 && !gnr && below == floors.items.size() && uint(in.at("word28"), 65535) == 0xd013)
                    level = 7;
                if (i) levels += ' ';
                levels += std::to_string(level);
                ++thresholdLabels;
            }
            expect(field(r, "staged_levels").display == levels, "Source threshold case " + in.at("name").text);
        }
    }
}

void validateInputs() {
    const auto base = parse(fixture("apply")).at("inputs");
    for (const auto &pair : std::map<std::string, std::string>{{"source_build", "\"linux\""}, {"controller_gnr", "1"},
         {"b4_probe_status", "256"}, {"edits", "{}"}, {"readbacks", "[]"}, {"prior_labels", "{}"},
         {"after_qt_setters", "19"}, {"before_final_ocp_return", "false"}, {"address", "0"}}) {
        auto in = base;
        in.members[pair.first] = parse(pair.second);
        rejected(in, true);
    }
    for (const char *reply : {"[]", "[0,0,0]", "[0,0,0,0,0]", "[0,0,256,0]", "[0,0,2.5,0]", "null"}) {
        auto in = base;
        in.members["readbacks"].members["fivra"].members["cd_reply"] = parse(reply);
        rejected(in, true);
    }
    for (const char *key : {"lineEdit_14", "lineEdit_6", "address", "faon"}) {
        const Edits changes{{key, "1"}};
        rejected(base, true, &changes);
        auto in = base;
        in.members["edits"].members[key] = string("1");
        rejected(in, true);
    }
    for (const char *value : {"unsupported", "0", "9", " ", "-2", "3.5"}) {
        const Edits changes{{"lineEdit_21", value}};
        rejected(base, true, &changes);
    }
    auto in = base;
    in.members["readbacks"].members["vcore"].members["cd_reply"] = parse("[0,0,20,0]");
    rejected(in, true);
    in = base;
    in.members["readbacks"].members["faon"].members["word28"] = number(20);
    rejected(in, true);
    in = base;
    in.members["before_final_ocp_return"] = parse("true");
    in.members["after_qt_setters"] = number(5);
    rejected(in, true);
    in = base;
    in.members["edits"].members[editors[0]] = string("");
    in.members["second_edits"] = parse("{\"lineEdit_12\":\"1\"}");
    rejected(in, true);
    in = parse(fixture("secondary")).at("inputs");
    in.members["readbacks"].members["vcore"].members.erase("word28");
    rejected(in, true);
    in.members["readbacks"].members["vcore"].members["cd_reply"] = parse("[0,0,11,0]");
    in.members["readbacks"].members["vcore"].members["word28"] = number(0);
    rejected(in, true);
    rejected(base, false);
    in = base;
    in.members.erase("edits");
    const Edits empty;
    rejected(in, false, &empty);
}

void badPublic(const BoardPanelResult &r) {
    expect(r.error && r.fields.empty() && r.panelTextEdits.empty(), "Failed public capture leaked earlier fields");
    ++publicRejected;
}
void publicCases() {
    const auto apply = fixture("apply"), secondary = fixture("secondary"), refresh = fixture("refresh");
    const auto g = decodeBoardPanelCapture(apply), s = decodeBoardPanelCapture(secondary), p = decodeBoardPanelCapture(refresh);
    expect(!g.error && !s.error && !p.error && g.panel == "w890_mb" && p.panelTextEdits.empty(), "Public fixture route");
    expect(field(g, "vcore_word28_write").display == "51309" && field(g, "ehv_word28_write").display == "51326" &&
           field(g, "label_24").raw == "51261" && field(g, "staged_levels").display == "4 2 3 5", "Public GNR fields");
    expect(field(s, "vcore_cd_write").display == "0" && field(s, "vcore_secondary_gate").raw == "0" &&
           field(s, "lineEdit_12").raw == "  +08 " && s.panelTextEdits[0].value == "  +08 " &&
           field(s, "vcore_first_edit").raw == "1" && field(s, "lineEdit_13").display == "7" &&
           field(s, "label_24").display == "8", "Public two-read Apply");
    expect(field(p, "staged_levels").display == "3 8 2 1" && field(p, "label_24").display == "3" &&
           field(p, "label_25").display == "8" && field(p, "label_44").raw.empty() && field(p, "label_44").display == "5" &&
           field(p, "label_45").display == "1" && field(p, "qt_setters").display == "8" &&
           field(p, "ehv_cd_slope").display == "19.98", "Public partial publication");
    publicAccepted += 3;
    const auto changed = simulateBoardPanelEdit(secondary, {{"lineEdit_12", "+01"}, {"lineEdit_20", ""}});
    expect(!changed.error && field(changed, "vcore_cd_write").display == "89" && field(changed, "fivra_word28_write").raw == "7" &&
           !find(changed, "faon_word28_write") && field(changed, "label_24").display == "8", "Public edit replaces both observations");
    ++publicAccepted;
    std::string restored = secondary;
    restored.replace(restored.find("51261"), 5, "53267");
    const auto low = decodeBoardPanelCapture(restored);
    expect(!low.error && field(low, "label_24").display == "7" && field(low, "vcore_secondary_gate").display == "restored",
           "Public A0 secondary word exit");
    ++publicAccepted;
    Edits blanks;
    for (const auto *editor : editors) blanks[editor] = "";
    const auto skipped = simulateBoardPanelEdit(apply, blanks);
    expect(!skipped.error && field(skipped, "pushButton_2").display == "Applied!" &&
           field(skipped, "staged_levels").display == "4 2 3 5", "Public blank Apply");
    for (const auto *editor : editors) expect(!find(skipped, editor), "Blank input changed a load-line setting");
    ++publicAccepted;
    badPublic(simulateBoardPanelEdit(secondary, {{"lineEdit_14", "1"}}));
    badPublic(simulateBoardPanelEdit(apply, {{"lineEdit_21", "unsupported"}}));
    badPublic(simulateBoardPanelEdit(refresh, {{"lineEdit_12", "2"}}));
    for (const auto &change : std::map<std::string, std::string>{{"\"w890\"", "\"w790\""}, {"32902", "4660"},
                                                                {"\"gnr_sp\": true", "\"gnr_sp\": false"}}) {
        std::string input = apply;
        input.replace(input.find(change.first), change.first.size(), change.second);
        badPublic(decodeBoardPanelCapture(input));
    }
}
}

int main(int argc, char **argv) {
    try {
        const auto report = parse(file("docs/validation/r7-w890-c-rea.json"));
        for (const auto &example : report.at("examples").items)
            for (const char *build : builds) compareOriginal(example.at("input"), example.at("observed"), build);
        compareTables(report);
        compareThresholds(report);
        validateInputs();
        publicCases();
        if (argc == 3 && std::string(argv[1]) == "--source-observations") {
            std::ifstream observations(argv[2]);
            expect(observations.is_open(), "Missing executable replay observations");
            std::string line;
            unsigned observed = 0;
            while (std::getline(observations, line)) {
                const auto record = parse(line);
                compareOriginal(record.at("input"), record.at("observed"), record.at("build").text.c_str());
                ++observed;
            }
            const auto scenarios = octool::core::capture_json::uint(report.at("counts").at("distinct_scenario_inputs"), 1000);
            expect(observed == 2 * scenarios,
                   "Incomplete ELF/PE observation stream");
        } else expect(argc == 1, "Unexpected W890 C test arguments");
        std::cout << "source_cases=" << sourceRows << " label_checks=" << labelChecks << " source_read_values=" << getterValues
                  << " source_write_values=" << writerValues << " source_slopes=" << scaledValues << " table_writes=" << tableWrites
                  << " threshold_labels=" << thresholdLabels
                  << " direct_rejections=" << directRejected << " public_accepted=" << publicAccepted
                  << " public_rejected=" << publicRejected << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
