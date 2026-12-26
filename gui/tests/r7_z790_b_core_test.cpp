// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "r4_z790_a.h"
#include "r6_z790_b.h"
#include "r7_z790_b.h"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
const char *const applyAction = "ocmb-ring-atom-apply";
const char *const readAction = "ocmb-ring-atom-read";
unsigned directCases = 0, directRejections = 0, publicCases = 0, publicRejections = 0;
unsigned menus = 0, selections = 0, actions = 0, vectors = 0, reports = 0, members = 0, candidates = 0;

void expect(bool condition, const std::string &message) {
    if (!condition) throw std::runtime_error(message);
}
Json json(const std::string &source) { return capture_json::Parser(source).parse(); }
Json stringValue(const std::string &source) {
    Json value;
    value.kind = Json::String;
    value.text = source;
    return value;
}
std::string file(const std::string &path) {
    const std::string source = __FILE__;
    std::ifstream in(source.substr(0, source.find_last_of("/\\") + 1) + "../../" + path, std::ios::binary);
    expect(static_cast<bool>(in), "Missing " + path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
std::string fixture(const std::string &name) { return file("analysis/fixtures/r7-z790-b-" + name + ".json"); }
const BoardPanelField *find(const BoardPanelResult &r, const std::string &control) {
    for (const auto &item : r.fields) if (item.control == control) return &item;
    return nullptr;
}
const BoardPanelField &field(const BoardPanelResult &r, const std::string &control) {
    const auto *item = find(r, control);
    expect(item != nullptr, "Missing " + control);
    return *item;
}
void number(const BoardPanelResult &r, const std::string &control, const std::string &value) {
    const auto &f = field(r, control);
    expect(f.raw == value && f.display == value && f.visible, control + " value, display or visibility");
}
void complete(const BoardPanelResult &r) {
    expect(!r.error && field(r, "capture_state").display == "complete", "Incomplete decode: " + r.detail);
}
BoardPanelResult decode(const Json &in, const char *action, const Edits *edits = nullptr) {
    BoardPanelResult r;
    r.board = "z790";
    r.pciVendor = 0x8086;
    r.action = action;
    decodeR7Z790B(in, r, edits);
    expect(!r.error, r.detail);
    ++directCases;
    return r;
}
void reject(const Json &in, const char *action, const Edits *edits = nullptr) {
    try { decode(in, action, edits); }
    catch (const std::invalid_argument &) { ++directRejections; return; }
    throw std::runtime_error("Unexpectedly accepted Z790 capture or edit");
}
Json readInput(const char *build, const char *view) {
    auto in = json("{\"pci_device\":42752,\"hedt_bdf\":-1}");
    in.members["source_build"] = stringValue(build);
    in.members["view"] = stringValue(view);
    return in;
}

void originalControls(const Json &edition, bool windows) {
    const auto &labels = edition.at("items").items;
    const auto &names = z790OcmbDomains();
    expect(labels.size() == names.size(), "Original constructor menu size");
    for (std::size_t i = 0; i < names.size(); ++i) expect(labels[i].text == names[i], "Constructor order or spelling");
    ++menus;
    auto input = json(fixture("ring-apply")).at("inputs");
    input.members["source_build"] = stringValue(windows ? "windows-1506" : "linux-1506");
    for (const auto &selection : edition.at("selection").items) {
        const unsigned index = capture_json::uint(selection.at("index"), 18);
        if (index < 7 || index > 10) continue;
        input.members["option"] = selection.at("index");
        input.members["ratio"] = json(index == 7 || index == 10 ? "36" : "26");
        const auto r = decode(input, applyAction);
        expect(r.panel == "intel_ctl" && field(r, "domain_2").display == names[index] &&
               field(r, "domain_2").raw == std::to_string(index) && field(r, "lineEdit_2").visible,
               "Original selected ratio row");
        expect(r.panelTextEdits.size() == 2 && r.panelTextEdits[0].control == "domain_2" &&
               r.panelTextEdits[0].minimumIndex == 7 && r.panelTextEdits[0].maximumIndex == 10 &&
               r.panelTextEdits[1].control == "lineEdit_2", "Editable ordinary controls");
        const auto &effects = selection.at("set_hidden").items;
        expect(effects.size() == 2, "Original visibility call count");
        for (const auto &effect : effects)
            expect(field(r, effect.items.at(0).text).visible == (effect.items.at(1).text == "false"), "Hidden Core controls");
        ++selections;
    }
    for (const auto &a : edition.at("actions").items) {
        input.members["option"] = a.at("index");
        input.members["ratio"] = a.at("value");
        input.members["core_text"] = a.at("core_text");
        const unsigned row = capture_json::uint(a.at("index"), 10);
        const auto r = decode(input, applyAction);
        complete(r);
        const auto &conversion = a.at("converted").items, &events = a.at("observed").items;
        const auto &dialog = a.at("dialog").items, &lookups = a.at("topology_lookups").items;
        number(r, "lineEdit_2", conversion.at(0).text);
        if (windows) number(r, "converted_core", conversion.at(1).text);
        else expect(conversion.size() == 1 && !find(r, "converted_core"), "ELF consumed the Core input");
        expect(field(r, "notice").raw == dialog.at(0).text && field(r, "notice").display == dialog.at(1).text,
               "Original Write dialog");
        if (row < 9) {
            const auto &setter = events.at(0).items;
            number(r, "setter_argument", setter.at(2).text);
            expect(field(r, "setter_argument").label == setter.at(1).text && !find(r, "ring_limit_max"), "Distinct setter row");
        } else {
            for (unsigned i = 0; i < 2; ++i) {
                const auto &event = events.at(i).items;
                const auto word = adl_mmio::word64(event.at(2));
                number(r, i ? "ring_limit_max" : "ring_limit_before_max", std::to_string(word & 255u));
                number(r, i ? "ring_limit_min" : "ring_limit_before_min", std::to_string((word >> 8) & 255u));
                if (windows) {
                    const std::string maskControl = i ? "limit_apply_mask" : "limit_read_mask";
                    const auto &mask = field(r, maskControl);
                    expect(mask.raw == lookups.at(i).text && mask.display == event.at(1).text, "Independent PE mask lookup");
                } else expect(event.at(1).kind == Json::Null, "Original ELF ring limit target");
            }
            expect(!find(r, "setter_argument"), "Wrong helper route");
        }
        if (!windows || row < 9)
            expect(lookups.empty() && !find(r, "limit_read_mask") && !find(r, "limit_apply_mask"), "Spurious target lookup");
        ++actions;
    }
}

// The PE report contains both the complete poll and a separate after-ready read.
// Feed the same captured words to both editions, then compare each one's own events and output.
Json observation(const Json &peEvents, const std::string &name) {
    auto capture = json("{\"poll\":[]}");
    auto &words = capture.members["poll"].items;
    for (const auto &event : peEvents.items)
        if (event.items.at(0).text == name && event.items.at(1).text == "read") words.push_back(event.items.at(2));
    expect(words.size() >= 2, "Missing paired PE getter observations");
    capture.members["after_ready"] = words.back();
    words.pop_back();
    return capture;
}
void readCount(const BoardPanelResult &r, const Json &events, const std::string &name) {
    unsigned count = 0;
    for (const auto &event : events.items)
        if (event.items.at(0).text == name && event.items.at(1).text == "read") ++count;
    const std::string readControl = name + "_reads_used";
    const auto &f = field(r, readControl);
    expect(f.raw == std::to_string(count) && !f.visible, "Original read count");
}
void originalReads(const Json &edition, const Json &pe, bool windows) {
    const char *build = windows ? "windows-1506" : "linux-1506";
    for (const auto &vector : edition.at("limit_vectors").items) {
        auto input = readInput(build, "ring-vector");
        input.members["limit_word"] = vector.at("capture");
        const auto r = decode(input, readAction);
        complete(r);
        const auto &expected = vector.at("max_then_min").items;
        number(r, "ring_limit_max", expected.at(0).text);
        number(r, "ring_limit_min", expected.at(1).text);
        expect(&field(r, "ring_limit_max") < &field(r, "ring_limit_min"), "Vector order");
        ++vectors;
    }
    for (const auto &report : edition.at("report_rows").items) {
        const auto i = capture_json::uint(report.at("fixture"), 7);
        const auto &allEvents = pe.at("report_rows").items.at(i).at("events");
        const auto ring = observation(allEvents, "ring"), atom = observation(allEvents, "atom");
        auto in = readInput(build, "report");
        in.members["ring"] = ring;
        in.members["atom"] = atom;
        const auto pair = decode(in, readAction);
        complete(pair);
        expect(pair.panel == "intel_report" && pair.panelTextEdits.empty(), "Report owner/editing");
        const auto &rows = report.at("rows").items;
        const std::string ringControl = "Rd_150max_ring_ratio", atomControl = "Rd_150max_atom_ratio";
        const auto &first = field(pair, ringControl), &second = field(pair, atomControl);
        expect(&first < &second && first.label == rows.at(0).items.at(0).text && second.label == rows.at(1).items.at(0).text,
               "Two original row labels or order");
        number(pair, ringControl, rows.at(0).items.at(1).text);
        number(pair, atomControl, rows.at(1).items.at(1).text);
        readCount(pair, report.at("events"), "ring");
        readCount(pair, report.at("events"), "atom");
        ++reports;

        const auto &panel = edition.at("panel_refresh").items.at(i);
        in = readInput(build, "atom-panel");
        in.members["atom"] = atom;
        const auto member = decode(in, readAction);
        complete(member);
        expect(member.panel == "intel_ctl" && !find(member, "ring_reads_used"), "Independent Atom panel getter");
        number(member, "atom_panel_ratio", panel.at("member_0x40").text);
        readCount(member, panel.at("events"), "atom");
        ++members;

        const auto &limit = edition.at("limit_report").items.at(i);
        in = readInput(build, "ring-report");
        in.members["ring"] = ring;
        in.members["limit_word"] = limit.at("limit_capture");
        const auto combined = decode(in, readAction);
        complete(combined);
        number(combined, "ocmb_ring_candidate", limit.at("ocmb_candidate").text);
        number(combined, "ring_limit_max", limit.at("max_then_min").items.at(0).text);
        number(combined, "ring_limit_min", limit.at("max_then_min").items.at(1).text);
        number(combined, "reported_ring_ratio", limit.at("combined_report_candidate").text);
        readCount(combined, limit.at("events_before_limit_read"), "ring");
        ++candidates;
    }
}

void boundaries() {
    const auto apply = json(fixture("ring-apply")).at("inputs");
    const auto pair = json(fixture("ring-atom-windows")).at("inputs");
    auto in = apply;
    in.members.erase("core_masks");
    auto r = decode(in, applyAction);
    expect(field(r, "capture_state").raw == "Core mask" && !find(r, "notice") && !find(r, "ring_limit_max"), "Missing mask");
    in = apply;
    in.members.erase("ring_limits");
    r = decode(in, applyAction);
    expect(field(r, "capture_state").raw == "ring limits" && !find(r, "limit_apply_mask") && !find(r, "notice"), "Missing limits");
    const Edits chooseAtom{{"domain_2", "8"}, {"lineEdit_2", "33"}};
    in.members.erase("core_masks");
    r = decode(in, applyAction, &chooseAtom);
    complete(r);
    expect(field(r, "setter_argument").display == "33" && !find(r, "limit_read_mask"), "Independent named setter");

    in = apply;
    in.members["source_build"] = stringValue("linux-1506");
    in.members["core_text"] = stringValue("unused");
    r = decode(in, applyAction);
    complete(r);
    expect(!find(r, "converted_core") && !find(r, "limit_read_mask") && !field(r, "lineEdit_75").visible,
           "ELF consulted the unused hidden editor");
    in = apply;
    in.members["ring_limits"] = json("{\"max\":26,\"min\":33}");
    reject(in, applyAction);
    in = apply;
    in.members["option"] = json("10");
    reject(in, applyAction);

    in = pair;
    in.members["ring"] = json("{\"poll\":[\"0x8000000000001234\"]}");
    r = decode(in, readAction);
    expect(field(r, "capture_state").raw == "ring ready reply" && !find(r, "Rd_150max_ring_ratio") && !find(r, "atom_reads_used"),
           "Incomplete first getter published values");
    in = pair;
    in.members["atom"].members.erase("after_ready");
    r = decode(in, readAction);
    expect(field(r, "capture_state").raw == "atom post-ready reply" && field(r, "Rd_150max_ring_ratio").display == "46" &&
           !find(r, "Rd_150max_atom_ratio"), "Incomplete second PE getter");
    in.members["source_build"] = stringValue("linux-1506");
    r = decode(in, readAction);
    complete(r);
    number(r, "Rd_150max_atom_ratio", "31");
    in = json(fixture("ring-report")).at("inputs");
    in.members["limit_word"] = Json();
    r = decode(in, readAction);
    expect(field(r, "ocmb_ring_candidate").display == "46" && !find(r, "ring_limit_max") &&
           !find(r, "reported_ring_ratio") && field(r, "capture_state").raw == "ring limits", "Pending outer report");

    for (const auto &entry : std::map<std::string, std::string>{{"option","11"}, {"ratio","45"}, {"core_text","\"3\""},
            {"core_masks","[1,1]"}, {"ring_limits","{\"max\":48,\"min\":300}"}, {"pci_device","42751"},
            {"hedt_bdf","0"}, {"source_build","\"unknown\""}, {"register","0"}}) {
        in = apply;
        in.members[entry.first] = json(entry.second);
        reject(in, applyAction);
    }
    for (const auto &bad : {Edits{{"domain_2", "6"}}, Edits{{"domain_2", "11"}}, Edits{{"lineEdit_75", "1"}},
                            Edits{{"lineEdit_2", "25"}}, Edits{{"lineEdit_2", "-1"}}, Edits{{"lineEdit_2", "bad"}}})
        reject(apply, applyAction, &bad);
    for (const auto &bad : {"{}", "{\"poll\":{}}", "{\"poll\":[\"0x1234\"]}",
            "{\"poll\":[\"0x0000000000004126\",\"0x8000000000004100\"]}",
            "{\"poll\":[],\"after_ready\":\"0x0000000000004126\"}", "{\"poll\":[],\"address\":1}"}) {
        in = pair;
        in.members["ring"] = json(bad);
        reject(in, readAction);
    }
    in = pair;
    in.members["ring"].members["poll"].items.assign(65, stringValue("0x8000000000000000"));
    reject(in, readAction);
    in = pair;
    in.members["view"] = stringValue("other");
    reject(in, readAction);
    reject(pair, readAction, &chooseAtom);
    reject(pair, "unknown");
}

void publicFixtures() {
    const auto apply = fixture("ring-apply");
    for (const auto &sample : {"ring-apply", "ring-atom-linux", "ring-atom-windows", "atom-panel", "ring-vector", "ring-report"}) {
        const auto r = decodeBoardPanelCapture(fixture(sample));
        complete(r);
        const std::string name(sample);
        if (name == "ring-apply") {
            number(r, "ring_limit_max", "48"); number(r, "ring_limit_min", "26");
            expect(field(r, "limit_read_mask").display == "0x4" && field(r, "notice").display == "Applied!", "Public simulated Apply");
        } else if (name == "ring-atom-linux" || name == "ring-atom-windows") {
            number(r, "Rd_150max_ring_ratio", name == "ring-atom-linux" ? "38" : "46");
            number(r, "Rd_150max_atom_ratio", name == "ring-atom-linux" ? "31" : "36");
        } else if (name == "atom-panel") number(r, "atom_panel_ratio", "34");
        else if (name == "ring-vector") { number(r, "ring_limit_max", "40"); number(r, "ring_limit_min", "192"); }
        else number(r, "reported_ring_ratio", "46");
        ++publicCases;
    }
    const auto edit = simulateBoardPanelEdit(apply, {{"domain_2", "10"}, {"lineEdit_2", "44"}});
    complete(edit);
    number(edit, "ring_limit_max", "44"); number(edit, "ring_limit_min", "28");
    ++publicCases;
    for (const auto &r : {simulateBoardPanelEdit(apply, {{"lineEdit_75", "2"}}),
                         simulateBoardPanelEdit(fixture("ring-report"), {{"lineEdit_2", "36"}})}) {
        expect(r.error && r.fields.empty() && r.panelTextEdits.empty(), "Public route rejection");
        ++publicRejections;
    }
}

void compareStream() {
    std::string line;
    while (std::getline(std::cin, line)) {
        const auto r = decodeBoardPanelCapture(line);
        complete(r);
        for (const auto &f : r.fields)
            std::cout << f.control << '\t' << f.label << '\t' << f.raw << '\t' << f.display << '\t' << f.visible << '\n';
        std::cout << "END\n";
    }
}
}

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--compare-stream") { compareStream(); return 0; }
        expect(argc == 1, "Unexpected Z790 ring/Atom test option");
        const auto report = file("docs/validation/r7-z790-b-rea.json");
        const auto original = capture_json::Parser(report, 262144, 32768).parse();
        const auto &editions = original.at("editions");
        for (const auto &entry : editions.members) {
            const bool windows = entry.first == "pe";
            originalControls(entry.second, windows);
            originalReads(entry.second, editions.at("pe"), windows);
        }
        expect(menus == 2 && selections == 8 && actions == 64 && vectors == 16 && reports == 16 && members == 16 && candidates == 16,
               "Archived original case count changed");
        boundaries();
        publicFixtures();
        std::cout << "direct_accepted=" << directCases << " direct_rejected=" << directRejections
                  << " public_accepted=" << publicCases << " public_rejected=" << publicRejections
                  << " original_menus=" << menus << " original_selections=" << selections << " original_actions=" << actions
                  << " original_vectors=" << vectors << " original_reports=" << reports << " original_atom_members=" << members
                  << " original_candidates=" << candidates << '\n';
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
