// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;

unsigned imports = 0, edits = 0, rejected = 0, assertions = 0;

void expect(bool condition, const std::string &message) {
    ++assertions;
    if (!condition) throw std::runtime_error(message);
}

std::string file(const std::string &name) {
    const std::string source = __FILE__;
    const auto path = source.substr(0, source.find_last_of("/\\") + 1) + "../../" + name;
    std::ifstream input(path.c_str(), std::ios::binary);
    if (!input) throw std::runtime_error("Cannot read " + path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

Json fixture(const std::string &stem) {
    return capture_json::Parser(file("analysis/fixtures/" + stem + ".json")).parse();
}

Json number(std::size_t value) {
    Json n;
    n.kind = Json::Number;
    n.text = std::to_string(value);
    return n;
}

// All strings in these closed fixture shapes are printable.
std::string quoted(const std::string &value) {
    std::string result = "\"";
    for (const char c : value) {
        if (static_cast<unsigned char>(c) < 32u) throw std::runtime_error("Unexpected control in fixture text");
        if (c == '"' || c == '\\') result += '\\';
        result += c;
    }
    return result + '"';
}

std::string encode(const Json &v) {
    if (v.kind == Json::String) return quoted(v.text);
    if (v.kind == Json::Null) return "null";
    if (v.kind == Json::Boolean || v.kind == Json::Number) return v.text;
    std::string out = v.kind == Json::Array ? "[" : "{";
    for (const auto &item : v.items) {
        if (out.size() > 1) out += ',';
        out += encode(item);
    }
    for (const auto &item : v.members) {
        if (out.size() > 1) out += ',';
        out += quoted(item.first) + ":" + encode(item.second);
    }
    return out + (v.kind == Json::Array ? ']' : '}');
}

BoardPanelResult load(const std::string &text) {
    ++imports;
    return decodeBoardPanelCapture(text);
}

BoardPanelResult change(const Json &capture, const Edits &values) {
    ++edits;
    return simulateBoardPanelEdit(encode(capture), values);
}

const BoardPanelField &field(const BoardPanelResult &r, const std::string &id) {
    expect(!r.error, r.action + " failed: " + r.detail);
    for (const auto &f : r.fields) if (f.control == id) return f;
    throw std::runtime_error(r.action + " missing " + id);
}

void value(const BoardPanelResult &r, const std::string &id, const std::string &raw, const std::string &display) {
    const auto &f = field(r, id);
    expect(f.visible && f.raw == raw && f.display == display, r.action + " " + id + " got " + f.raw + "/" + f.display);
}

void fail(const BoardPanelResult &r) {
    expect(r.error != 0 && !r.detail.empty() && r.fields.empty() && r.panelTextEdits.empty(), "Rejected input leaked form state");
    ++rejected;
}

void bundled(const Json &report) {
    expect(report.at("fixtures").items.size() == 13, "Ten R7 samples and three legacy captures");
    for (const auto &row : report.at("fixtures").items) {
        const auto result = load(file(row.at("file").text));
        expect(!result.error && result.board == "w890" && result.pciVendor == 0x8086 &&
               result.panel == row.at("panel").text && result.action == row.at("action").text,
               row.at("file").text + " " + result.detail);
        expect(result.panelTextEdits.size() == capture_json::uint(row.at("editor_count"), 7), "Fixture editor count");
        for (const auto &check : row.at("checks").items)
            value(result, check.items.at(0).text, check.items.at(1).text, check.items.at(2).text);
    }
}

void upperWord(Json &bytes, const Json &word) {
    const auto n = capture_json::uint(word, 65535);
    bytes.items.at(2) = number(n & 255);
    bytes.items.at(3) = number(n >> 8);
}

void voltages(const Json &oracle, const std::string &os) {
    const auto &rows = oracle.at("voltage").items;
    expect(rows.size() == 6, "Native primary voltage form");
    auto board = fixture("r7-w890-a-board-vcore1");
    auto &bus = board.members.at("inputs");
    bus.members.at("original_os").text = os;
    auto primary = fixture("r7-w890-d-board-voltage-apply");
    auto &input = primary.members.at("inputs");
    input.members.at("source_build").text = os + "-1506";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &row = rows.at(i);
        upperWord(bus.members.at("refresh_trace").items.at(i * 6 + 3).members.at("bytes"), row.at("raw_word"));
        input.members.at("readback_mv").members.at(row.at("control").text) = row.at("observed_mv");
    }
    const auto read = load(encode(board));
    const auto full = load(encode(primary));
    expect(read.panel == "w890_mb" && read.panelTextEdits.empty() && full.panelTextEdits.size() == rows.size(),
           "Board read and primary Apply must expose their respective forms");
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &row = rows.at(i);
        const auto &name = row.at("control").text, &edit = row.at("editor").text, &mv = row.at("observed_mv").text;
        expect(read.fields.at(i).control == name && full.panelTextEdits.at(i).control == edit, "Six-rail order");
        const auto &request = row.at("requested").text;
        expect(full.panelTextEdits.at(i).value == request && request != mv, "Independent edit/readback pair");
        value(read, name, row.at("raw_word").text, mv);
        value(full, name, mv, mv);
        value(full, edit, request, request);
    }
    value(full, "pushButton", "QMessageBox::information", "Applied!");
    std::vector<std::string> expectedOrder, actualOrder;
    for (const auto &row : rows) expectedOrder.push_back(row.at("editor").text);
    expectedOrder.push_back("pushButton");
    for (const auto &row : rows) expectedOrder.push_back(row.at("control").text + "_readback");
    for (const auto &row : rows) expectedOrder.push_back(row.at("control").text);
    for (const auto &f : full.fields)
        if (std::find(expectedOrder.begin(), expectedOrder.end(), f.control) != expectedOrder.end())
            actualOrder.push_back(f.control);
    expect(actualOrder == expectedOrder, "Primary requests, one notice, independent reads and publication order");
    expect(field(full, "label_10").label == (os == "linux" ? "FAON_1.0v_In" : "FAON_0.77v_In"), "Edition-specific rail caption");
    auto legacy = fixture("r6-w890-vcore2-refresh");
    auto &devices = legacy.members.at("inputs").members.at("devices").items;
    upperWord(devices.at(0).members.at("pages").items.at(1), rows.at(1).at("raw_word"));
    upperWord(devices.at(1).members.at("pages").items.at(1), rows.at(5).at("raw_word"));
    const auto pageOne = load(encode(legacy));
    for (const char *id : {"label_9", "label_18"}) {
        const auto &mv = field(read, id).display;
        value(pageOne, id, mv, mv);
    }
    Edits sparse;
    for (const auto &row : rows) sparse[row.at("editor").text] = "";
    sparse["lineEdit"] = "1780";
    sparse["lineEdit_9"] = "1155";
    const auto two = change(primary, sparse);
    value(two, "lineEdit", "1780", "1780");
    value(two, "lineEdit_9", "1155", "1155");
    expect(std::none_of(two.fields.begin(), two.fields.end(), [](const BoardPanelField &f) {
        return f.control == "lineEdit_2" || f.control == "lineEdit_3" || f.control == "lineEdit_4" || f.control == "lineEdit_5";
    }), "Blank edits made a request");
    for (const auto &row : rows) value(two, row.at("control").text, row.at("observed_mv").text, row.at("observed_mv").text);
    for (std::size_t completed = 0; completed <= rows.size(); ++completed) {
        input.members["after_qt_setters"] = number(completed);
        const auto stopped = load(encode(primary));
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto &row = rows.at(i);
            const auto &id = row.at("control").text, &mv = row.at("observed_mv").text;
            value(stopped, id + "_readback", mv, mv);
            value(stopped, id, i < completed ? mv : "", i < completed ? mv : input.at("prior_labels").at(id.c_str()).text);
        }
    }
    input.members.erase("after_qt_setters");
    input.members["before_getter_return"] = number(14);
    bus.members["late_ocp_cut"] = capture_json::Parser("true").parse();
    for (const auto *capture : {&primary, &board}) {
        const auto pending = load(encode(*capture));
        value(pending, "qt_setters", "0", "0");
        for (const auto &row : rows) {
            const auto &id = row.at("control").text;
            value(pending, id, "", capture->at("inputs").at("prior_labels").at(id.c_str()).text);
        }
    }
    input.members.at("before_getter_return") = number(6);
    input.members.at("readback_mv").members.erase("label_18");
    const auto fifth = load(encode(primary));
    value(fifth, "typed_getter_returns", "5", "5");
    value(fifth, "qt_setters", "0", "0");
    expect(std::none_of(fifth.fields.begin(), fifth.fields.end(), [](const BoardPanelField &f) {
        return f.control == "label_18_readback";
    }), "Sixth getter result appeared before return");
    for (const auto &row : rows) {
        const auto &id = row.at("control").text;
        value(fifth, id, "", input.at("prior_labels").at(id.c_str()).text);
    }
}

void motherboardPublication(const Json &oracle, const std::string &os) {
    auto loadline = fixture("r7-w890-c-board-loadline-apply");
    loadline.members.at("action").text = "board-loadline-refresh";
    loadline.members.at("inputs").members.erase("edits");
    auto ec = fixture("r7-w890-b-ec-rails-refresh");
    const auto &all = oracle.at("motherboard_order").items;
    expect(all.size() == 19, "Native motherboard refresh size");
    const std::pair<Json *, const char *> projections[] = {
        std::make_pair(&loadline, "loadline"),
        std::make_pair(&ec, "ec")
    };
    for (const auto &projection : projections) {
        const auto &rows = oracle.at(projection.second).items;
        auto &input = projection.first->members.at("inputs");
        input.members.at("source_build").text = os + "-1506";
        for (std::size_t setters = 0; setters <= all.size(); ++setters) {
            if (setters == all.size()) input.members.erase("after_qt_setters");
            else input.members["after_qt_setters"] = number(setters);
            const auto result = load(encode(*projection.first));
            value(result, "qt_setters", std::to_string(setters), std::to_string(setters));
            std::vector<std::string> observed;
            for (const auto &f : result.fields)
                if (input.at("prior_labels").members.count(f.control)) observed.push_back(f.control);
            expect(observed.size() == rows.size(), "Incorrect number of labels in motherboard projection");
            for (std::size_t i = 0; i < rows.size(); ++i) {
                const auto &row = rows.at(i);
                const auto &id = row.at("control").text;
                const auto ordinal = capture_json::uint(row.at("ordinal"), 19);
                expect(observed.at(i) == id && all.at(ordinal - 1).text == id, "Different motherboard setter receiver");
                value(result, id, setters >= ordinal ? row.at("raw").text : "",
                      setters >= ordinal ? row.at("display").text : input.at("prior_labels").at(id.c_str()).text);
            }
        }
    }
}

void vrmWindow(const Json &oracle, const std::string &os) {
    const auto source = fixture("r7-w890-a-rail-window");
    const auto old = fixture("r6-w890-rail-apply");
    const auto &setters = oracle.at("rail_setters").items;
    expect(setters.size() == 42, "Native VRM refresh size");
    for (const auto &group : oracle.at("rail_groups").items) {
        auto read = source, apply = old;
        const auto transfers = capture_json::uint(group.items.at(0), 76);
        const auto count = capture_json::uint(group.items.at(1), 42);
        read.members.at("inputs").members.at("original_os").text = os;
        for (auto *capture : {&read, &apply}) {
            auto &in = capture->members.at("inputs");
            in.members.at("refresh_trace").items.resize(transfers);
            in.members["prior_controls"] = source.at("inputs").at("prior_controls");
        }
        const auto a = load(encode(read)), b = load(encode(apply));
        expect(a.panel == "w890_vrm_module" && b.panel == a.panel && a.panelTextEdits.empty() && b.panelTextEdits.size() == 7,
               "Independent VRM window form");
        value(a, "rail_published", std::to_string(count), std::to_string(count));
        value(b, "rail_published", std::to_string(count), std::to_string(count));
        const auto notice = std::find_if(b.fields.begin(), b.fields.end(), [](const BoardPanelField &f) {
            return f.control == "pushButton_4";
        });
        expect(static_cast<std::size_t>(b.fields.end() - notice) > count, "Legacy form missing post-notice fields");
        for (std::size_t i = 0; i < count; ++i) {
            const auto &row = setters.at(i).items;
            const auto &id = row.at(0).text;
            const auto &f = a.fields.at(i);
            expect(f.control == id && (id.find("comboBox") == 0 ? f.raw : f.display) == row.at(1).text, "VRM setter order/value " + id);
            expect(std::next(notice, static_cast<std::ptrdiff_t>(i + 1))->control == id, "Legacy VRM setter order " + id);
            value(b, id, f.raw, f.display);
        }
        for (const auto &p : source.at("inputs").at("prior_controls").members) {
            const auto &f = field(a, p.first);
            value(b, p.first, f.raw, f.display);
            const auto end = std::next(setters.begin(), static_cast<std::ptrdiff_t>(count));
            const bool published = std::any_of(setters.begin(), end, [&](const Json &v) { return v.items[0].text == p.first; });
            if (!published) value(a, p.first, p.second.text, p.second.text);
        }
        value(b, "pushButton_4", "", "Applied!");
        expect(std::none_of(a.fields.begin(), a.fields.end(), [](const BoardPanelField &f) {
            return f.control == "pushButton_4" || f.control.find("rail_write_") == 0;
        }), "Read-only VRM refresh acquired Apply outputs");
    }
    const auto modes = fixture("r6-w890-rail-modes");
    auto window = source;
    auto &readInput = window.members.at("inputs");
    readInput.members.at("original_os").text = os;
    readInput.members.at("mode_reply_at_80") = modes.at("inputs").at("constructor_modes_at_80").items.at(0);
    const auto read = load(encode(window)), applied = load(encode(modes));
    value(applied, "rail_base_exponent", "-9", "-9");
    value(applied, "rail_vcore_read_exponent", "-7", "-7");
    value(read, "lineEdit", "64", "500");
    for (const auto &row : setters) {
        const auto &id = row.items.at(0).text;
        const auto &f = field(applied, id);
        value(read, id, f.raw, f.display);
    }
}

void routeIsolation(const Json &report) {
    const auto voltage = fixture("r7-w890-d-board-voltage-apply");
    const auto levels = fixture("r7-w890-c-board-loadline-apply");
    const auto rail = fixture("r6-w890-rail-apply");
    for (const auto &row : report.at("fixtures").items) {
        const auto base = capture_json::Parser(file(row.at("file").text)).parse();
        auto wrong = base;
        wrong.members.at("gnr_sp") = capture_json::Parser("false").parse();
        fail(load(encode(wrong)));
        wrong = base;
        wrong.members.at("pci_vendor") = number(0x1022);
        fail(load(encode(wrong)));
        wrong = base;
        wrong.members.at("board").text = "w790";
        wrong.members.at("gnr_sp") = capture_json::Parser("false").parse();
        fail(load(encode(wrong)));
        if (row.at("editor_count").text == "0") fail(change(base, {{"lineEdit","1"}}));
    }
    fail(change(voltage, {{"lineEdit_12", "2"}}));
    fail(change(levels, {{"lineEdit_9", "2"}}));
    fail(change(rail, {{"lineEdit_9", "2"}}));
    auto wrong = levels;
    wrong.members.at("action") = voltage.at("action");
    fail(load(encode(wrong)));
    wrong = fixture("r7-w890-a-board-vcore1");
    wrong.members.at("action").text = "vrm-rail-refresh";
    fail(load(encode(wrong)));
    const auto secondary = change(levels, {{"lineEdit_12","7"}});
    value(secondary, "lineEdit_12", "7", "7");
    value(secondary, "label_24", "51261", "4");
    const auto previous = load(encode(rail));
    const auto legacy = change(rail, {{"lineEdit_12","2"}});
    expect(field(legacy, "rail_write_loadline").raw != field(previous, "rail_write_loadline").raw, "Legacy FAON edit ignored");
    value(legacy, "lineEdit_12", field(previous, "lineEdit_12").raw, "1.25");
    value(load(encode(voltage)), "label_18", "1093", "1093");
}
}

int main() {
    try {
        const auto report = capture_json::Parser(file("docs/validation/r7-w890-preintegration.json"), 131072, 16384).parse();
        bundled(report);
        const auto &oracle = report.at("original_oracle");
        for (const char *os : {"linux", "windows"}) {
            voltages(oracle, os);
            motherboardPublication(oracle, os);
            vrmWindow(oracle, os);
        }
        routeIsolation(report);
        std::cout << "W890 platform public imports=" << imports << " edits=" << edits << " rejected=" << rejected
                  << " assertions=" << assertions << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "W890 platform test: " << e.what() << '\n';
        return 1;
    }
}
