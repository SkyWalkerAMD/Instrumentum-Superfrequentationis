// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_w890_d.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <set>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
const char *const action = "board-voltage-apply";
const std::array<const char *, 2> builds{{"linux-1506", "windows-1506"}};
unsigned assertions = 0, sourceCases = 0, originalParses = 0, originalRequests = 0;
unsigned originalReadbacks = 0, originalLabels = 0, originalOrdered = 0;
unsigned qtCases = 0, maskCases = 0, prefixCases = 0, rejected = 0, publicExamples = 0;
unsigned directCalls = 0, publicImports = 0, publicEdits = 0;

void expect(bool ok, const std::string &why) {
    ++assertions;
    if (!ok) throw std::runtime_error(why);
}
std::string file(const std::string &name) {
    const std::string self = __FILE__;
    const auto path = self.substr(0, self.find_last_of("/\\") + 1) + "../../" + name;
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in) throw std::runtime_error("Could not read " + path);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
std::string fixture(const char *name) {
    return file(std::string("analysis/fixtures/r7-w890-d-board-voltage-") + name + ".json");
}
Json parse(const std::string &s) { return capture_json::Parser(s, 262144, 32768).parse(); }
Json string(const std::string &s) { Json j; j.kind = Json::String; j.text = s; return j; }
Json number(std::size_t v) { Json j; j.kind = Json::Number; j.text = std::to_string(v); return j; }
const BoardPanelField *find(const BoardPanelResult &r, const std::string &id) {
    for (const auto &field : r.fields)
        if (field.control == id) return &field;
    return nullptr;
}
const BoardPanelField &field(const BoardPanelResult &r, const std::string &id) {
    const auto *f = find(r, id);
    if (!f) throw std::runtime_error("Missing field " + id + " in " + r.action);
    return *f;
}
BoardPanelResult direct(const Json &in) {
    ++directCalls;
    BoardPanelResult r;
    r.board = "w890";
    r.action = action;
    r.pciVendor = 0x8086;
    decodeR7W890D(in, r);
    return r;
}
BoardPanelResult importCapture(const std::string &source) {
    ++publicImports;
    return decodeBoardPanelCapture(source);
}
BoardPanelResult editCapture(const std::string &source, const Edits &edits) {
    ++publicEdits;
    return simulateBoardPanelEdit(source, edits);
}
const std::string &caption(const Json &row, const std::string &build) {
    return row.at(build == "windows-1506" ? "caption_pe" : "caption_elf").text;
}

// Translate the fixed replay's independent caller, previous widget state and
// getter observations to the bounded capture. Expected output comes separately
// from the original instructions' recorded events.
Json inputsFromSource(const Json &c, const Json &rows, const std::string &build) {
    Json in = parse("{}"), edits = parse("{}"), reads = parse("{}"), second = parse("{}"), prior = parse("{}");
    const auto &cut = c.at("cut").text;
    std::size_t editors = rows.items.size(), returned = rows.items.size();
    if (cut.compare(0, 8, "request-") == 0) {
        const auto i = static_cast<std::size_t>(std::stoul(cut.substr(8)));
        in.members["at_request"] = rows.items.at(i).at("edit");
        editors = i + 1;
        returned = 0;
    } else if (cut == "notice") {
        in.members["dialog_open"] = parse("true");
        returned = 0;
    } else if (cut.compare(0, 7, "getter-") == 0) {
        const auto i = static_cast<std::size_t>(std::stoul(cut.substr(7)));
        in.members["before_getter_return"] = number(i + 1);
        returned = std::min(returned, i);
    } else if (cut.compare(0, 7, "setter-") == 0) {
        in.members["after_qt_setters"] = number(std::stoul(cut.substr(7)));
    }
    for (std::size_t i = 0; i < rows.items.size(); ++i) {
        const auto &row = rows.items[i];
        const auto &edit = row.at("edit").text, &label = row.at("display").text;
        const auto &first = c.at("first").items.at(i), &next = c.at("second").items.at(i);
        edits.members[edit] = first;
        if (i < editors && !first.text.empty() && next.text != first.text) second.members[edit] = next;
        prior.members[label] = c.at("prior").items.at(i);
        if (i < returned) reads.members[label] = c.at("readback").items.at(i);
    }
    in.members["source_build"] = string(build);
    in.members["edits"] = edits;
    if (!second.members.empty()) in.members["second_edits"] = second;
    in.members["prior_labels"] = prior;
    in.members["readback_mv"] = reads;
    return in;
}

void compare(const BoardPanelResult &r, const Json &c, const Json &observed, const Json &rows, const std::string &build) {
    expect(!r.error && r.panel == "w890_mb" && r.panelTextEdits.size() == 6, "Original W890 form and six editors");
    const auto &events = observed.at("events").items;
    const auto &boundary = observed.at("boundary").text;
    expect(field(r, "outcome").raw == boundary && field(r, "qt_setters").raw == observed.at("setters").text,
           "Original Apply/refresh stop: " + c.at("name").text);
    std::size_t getters = 0, byteReads = 0, at = 0, getter = 0;
    for (const auto &e : events) if (e.items.at(0).text == "getter") ++getters;
    const auto returned = getters - (boundary.compare(0, 7, "getter-") == 0 ? 1u : 0u);
    bool notice = false;
    std::set<std::string> requests, published;
    std::map<std::string, std::string> first, second;
    // The projected Qt conversion, request, dialog, independent returns and
    // completed setters must preserve the order actually observed in each image.
    const auto ordered = [&](const std::string &id) {
        while (at < r.fields.size() && r.fields[at].control != id) ++at;
        expect(at < r.fields.size(), "Incorrect source event order at " + id);
        ++at;
        ++originalOrdered;
    };
    for (const auto &e : events) {
        const auto &v = e.items;
        const auto &op = v.at(0).text;
        if (op == "text") {
            (v.at(2).text == "1" ? first : second)[v.at(1).text] = v.at(3).text;
        } else if (op == "parse") {
            const auto &id = v.at(1).text;
            const std::string parsedControl = id + "_parsed";
            const auto &f = field(r, parsedControl);
            expect(f.raw == second.at(id) && f.display == v.at(2).text, "Original Qt toUInt for " + id);
            ordered(f.control);
            ++originalParses;
        } else if (op == "request") {
            const auto &id = v.at(1).text;
            const auto &f = field(r, id);
            expect(f.raw == second.at(id) && f.display == v.at(4).text &&
                   f.label.find(" / " + v.at(3).text + " / parent " + v.at(2).text) != std::string::npos,
                   "Original typed helper, owner and argument for " + id);
            requests.insert(id);
            ordered(id);
            ++originalRequests;
        } else if (op == "notice") {
            const std::string button = "pushButton";
            const auto &f = field(r, button);
            expect(f.label == v.at(1).text && f.display == v.at(2).text, "Original Write information dialog");
            ordered(f.control);
            notice = true;
        } else if (op == "byte-read") {
            ++byteReads;
        } else if (op == "getter") {
            if (getter < returned && getter < rows.items.size()) {
                const auto &row = rows.items[getter];
                const std::string readbackControl = row.at("display").text + "_readback";
                const auto &f = field(r, readbackControl);
                expect(f.raw == c.at("readback").items.at(getter).text && f.display == f.raw &&
                       f.label.find(" / " + v.at(1).text + " / parent " + v.at(2).text) != std::string::npos,
                       "Independent typed getter " + f.control);
                ordered(f.control);
                ++originalReadbacks;
            }
            ++getter;
        } else if (op == "publish") {
            const auto &id = v.at(1).text;
            expect(field(r, id).raw == v.at(2).text, "Original voltage setter value " + id);
            published.insert(id);
            ordered(id);
        }
    }
    expect(field(r, "ec_reads").raw == std::to_string(byteReads) &&
           field(r, "typed_getter_entries").raw == std::to_string(getters) &&
           field(r, "typed_getter_returns").raw == std::to_string(returned) &&
           (find(r, "pushButton") != nullptr) == notice, "Original dialog and reader prefix");
    for (std::size_t i = 0; i < rows.items.size(); ++i) {
        const auto &row = rows.items[i];
        const auto &edit = row.at("edit").text, &label = row.at("display").text;
        const auto &seed = c.at("first").items.at(i).text;
        const auto &last = second.count(edit) ? second.at(edit) : seed;
        const auto &widget = r.panelTextEdits[i];
        expect(widget.control == edit && widget.label == caption(row, build) && widget.value == last &&
               widget.maximumIndex == -1, "Original editor identity, caption and current text: " + edit);
        const auto &f = field(r, label);
        expect(f.label == caption(row, build) && f.display == observed.at("display").items.at(i).text &&
               f.raw.empty() == (published.count(label) == 0), "Original displayed label: " + label);
        expect((find(r, edit) != nullptr) == (requests.count(edit) != 0) &&
               (find(r, edit + "_parsed") != nullptr) == (requests.count(edit) != 0) &&
               (find(r, label + "_readback") != nullptr) == (i < returned),
               "Unexpected early or missing observation: " + edit);
        const auto *firstField = find(r, edit + "_first");
        expect((firstField != nullptr) == (second.count(edit) && first.at(edit) != last) &&
               (!firstField || firstField->raw == first.at(edit)), "First/second editor observations: " + edit);
        ++originalLabels;
    }
    ++sourceCases;
}

void nativeConversions(const Json &report, const Json &base) {
    const auto &rows = report.at("rows").items;
    for (const char *build : builds) {
        for (const auto &value : report.at("qt_parser_values").members) {
            Json in = base;
            in.members["source_build"] = string(build);
            Json second = parse("{}");
            for (const auto &row : rows) second.members[row.at("edit").text] = string(value.first);
            in.members["second_edits"] = second;
            const auto r = direct(in);
            const unsigned parsed = capture_json::uint(value.second, std::numeric_limits<unsigned>::max());
            for (const auto &row : rows) {
                const auto &id = row.at("edit").text;
                const unsigned cap = capture_json::uint(row.at("maximum_mv"), 65535);
                expect(field(r, id + "_parsed").display == value.second.text &&
                       field(r, id).display == std::to_string(std::min(cap, parsed)),
                       "Fixed native Qt parse and caller saturation for " + id);
            }
            ++qtCases;
        }
    }
}

void publicationPrefixes(const Json &rows, const Json &base) {
    // The complete source observation orders all fourteen typed getters before
    // setter 1. Test every selectable stop against the independent capture.
    for (unsigned ordinal = 1; ordinal <= 14; ++ordinal) {
        auto in = base;
        in.members["before_getter_return"] = number(ordinal);
        for (std::size_t i = ordinal - 1; i < rows.items.size(); ++i)
            in.members["readback_mv"].members.erase(rows.items[i].at("display").text);
        const auto r = direct(in);
        expect(field(r, "qt_setters").raw == "0" && field(r, "typed_getter_entries").raw == std::to_string(ordinal) &&
               field(r, "typed_getter_returns").raw == std::to_string(ordinal - 1), "Pending typed getter");
        for (std::size_t i = 0; i < rows.items.size(); ++i) {
            const auto &label = rows.items[i].at("display").text;
            expect(field(r, label).raw.empty() && field(r, label).display == base.at("prior_labels").at(label.c_str()).text &&
                   (find(r, label + "_readback") != nullptr) == (i + 1 < ordinal), "Staged versus published voltage");
        }
        ++prefixCases;
    }
    for (unsigned setters = 0; setters <= 6; ++setters) {
        auto in = base;
        in.members["after_qt_setters"] = number(setters);
        const auto r = direct(in);
        for (std::size_t i = 0; i < rows.items.size(); ++i) {
            const auto &label = rows.items[i].at("display").text;
            const auto &mv = base.at("readback_mv").at(label.c_str()).text;
            const auto &prior = base.at("prior_labels").at(label.c_str()).text;
            expect(field(r, label + "_readback").raw == mv && field(r, label).display == (i < setters ? mv : prior),
                   "Independent retained and published label prefix");
        }
        ++prefixCases;
    }
}

void publicFixtures(const Json &report, const std::string &sample) {
    const auto &examples = report.at("examples").items;
    const auto &rows = report.at("rows");
    for (const auto &e : examples) {
        const auto &c = e.at("input"), &observed = e.at("observation");
        const auto &name = c.at("name").text;
        if (name == "independent-readbacks" || name == "continued-after-two-published") {
            const bool partial = name == "continued-after-two-published";
            compare(importCapture(partial ? fixture("partial") : sample), c, observed, rows, builds[partial ? 1 : 0]);
            ++publicExamples;
        }
    }
    expect(publicExamples == 2, "Both bundled fixtures must match complete source examples");
    const auto base = parse(sample).at("inputs");
    for (unsigned mask = 0; mask < 64; ++mask) {
        Edits overrides;
        for (std::size_t i = 0; i < rows.items.size(); ++i) {
            const auto &id = rows.items[i].at("edit").text;
            overrides[id] = (mask & (1u << i)) ? base.at("edits").at(id.c_str()).text : "";
        }
        const auto r = editCapture(sample, overrides);
        expect(!r.error && field(r, "pushButton").display == "Applied!", "Blank and mixed public Apply");
        for (const auto &row : rows.items) {
            const auto &edit = row.at("edit").text, &label = row.at("display").text;
            expect((find(r, edit) != nullptr) == !overrides.at(edit).empty() &&
                   field(r, label).display == base.at("readback_mv").at(label.c_str()).text, "Independent displayed mV");
        }
        ++maskCases;
    }
    const auto changed = editCapture(sample, {{"lineEdit", "4294967295"}, {"lineEdit_3", "  +01150 "}});
    expect(!changed.error && field(changed, "lineEdit_parsed").display == "4294967295" &&
           field(changed, "lineEdit").display == "2800" && field(changed, "lineEdit_3").display == "1150" &&
           field(changed, "label_8").raw == "1699" && field(changed, "label_10").raw == "1007", "Public edited captures");
}

void reject(const Json &in) {
    try { direct(in); }
    catch (const std::invalid_argument &) { ++rejected; return; }
    throw std::runtime_error("Unexpected accepted W890 capture");
}
void badPublic(const BoardPanelResult &r) {
    expect(r.error && r.fields.empty() && r.panelTextEdits.empty(), "Rejected capture cleared its public form");
    ++rejected;
}
void invalid(const std::string &sample) {
    const auto base = parse(sample).at("inputs");
    for (const auto &entry : std::map<std::string, std::string>{
             {"source_build", "\"other\""}, {"edits", "[]"}, {"prior_labels", "{}"}, {"readback_mv", "[]"},
             {"second_edits", "{\"lineEdit_11\":\"0\"}"}, {"dialog_open", "false"},
             {"at_request", "\"lineEdit_8\""}, {"before_getter_return", "0"}, {"after_qt_setters", "7"},
             {"unknown", "true"}}) {
        auto in = base;
        in.members[entry.first] = parse(entry.second);
        reject(in);
    }
    for (const auto &v : {"-1", "2147483648", "1.5", "\"987\""}) {
        auto in = base;
        in.members["readback_mv"].members["label_10"] = parse(v);
        reject(in);
    }
    auto in = base;
    in.members["second_edits"] = parse("{\"lineEdit_2\":\"99\"}");
    in.members["edits"].members["lineEdit_2"] = string("");
    reject(in);
    in = base;
    in.members["dialog_open"] = parse("true");
    reject(in); // Future getters in a dialog-only capture.
    in.members["readback_mv"] = parse("{}");
    in.members["after_qt_setters"] = number(2);
    reject(in);
    in = base;
    in.members["readback_mv"].members.erase("label_10");
    reject(in);
    in = base;
    in.members["edits"].members["lineEdit_6"] = string("");
    reject(in);
    in = base;
    in.members["before_getter_return"] = number(15);
    reject(in);
    in = base;
    in.members["readback_mv"] = parse("{}");
    in.members["at_request"] = string("lineEdit_2");
    in.members["edits"].members["lineEdit_2"] = string("");
    reject(in);
    in.members["edits"].members["lineEdit_2"] = string("1775");
    in.members["second_edits"] = parse("{\"lineEdit_4\":\"1815\"}");
    reject(in);
    in = base;
    in.members["prior_labels"].members["label_18"] = number(1103);
    reject(in);
    badPublic(editCapture(sample, {{"lineEdit_10", "1"}}));
    badPublic(editCapture(sample, {{"lineEdit", std::string(BoardPanelCaptureMaxBytes + 1, '1')}}));
    for (const auto &replace : std::map<std::string, std::string>{{"32902", "4660"}, {"true", "false"},
                                                                {"\"w890\"", "\"w790\""}, {action, "unknown-panel-action"}}) {
        auto changed = sample;
        changed.replace(changed.find(replace.first), replace.first.size(), replace.second);
        badPublic(importCapture(changed));
    }
    const auto resumed = importCapture(sample);
    expect(!resumed.error && field(resumed, "label_8").raw == "1699", "Reimport after rejection");
}
}

int main(int argc, char **argv) {
    try {
        const auto report = parse(file("docs/validation/r7-w890-d-rea.json"));
        const auto &rows = report.at("rows");
        const std::string normal = fixture("apply");
        for (const auto &e : report.at("examples").items)
            for (const char *build : builds)
                compare(direct(inputsFromSource(e.at("input"), rows, build)), e.at("input"), e.at("observation"), rows, build);
        const auto base = parse(normal).at("inputs");
        nativeConversions(report, base);
        publicationPrefixes(rows, base);
        publicFixtures(report, normal);
        invalid(normal);
        unsigned streamed = 0;
        if (argc == 3 && std::string(argv[1]) == "--source-observations") {
            std::ifstream in(argv[2]);
            if (!in) throw std::runtime_error("Could not read original observation stream");
            std::string line;
            while (std::getline(in, line)) {
                const auto e = parse(line);
                compare(importCapture(e.at("capture").text), e.at("input"), e.at("observation"), rows, e.at("build").text);
                ++streamed;
            }
            expect(streamed == capture_json::uint(report.at("counts").at("original_router_entries"), 1000),
                   "Incomplete original observation stream");
        } else expect(argc == 1, "Unsupported W890 voltage test arguments");
        std::cout << "original_comparisons=" << sourceCases << " stream_comparisons=" << streamed
                  << " parses=" << originalParses << " requests=" << originalRequests << " returned_voltages=" << originalReadbacks
                  << " visible_labels=" << originalLabels << " ordered_events=" << originalOrdered
                  << " qt_cases=" << qtCases << " model_prefixes=" << prefixCases << " public_masks=" << maskCases
                  << " public_fixtures=" << publicExamples << " direct_calls=" << directCalls
                  << " public_imports=" << publicImports << " public_edits=" << publicEdits
                  << " rejected=" << rejected << " assertions=" << assertions << '\n';
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
