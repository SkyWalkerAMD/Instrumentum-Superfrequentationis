// SPDX-License-Identifier: GPL-2.0-only
#include "r7_z790_d.h"
#include "bounded_json.h"

#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace octool::core;
namespace {
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
const char *const menuAction = "vf-points-list", *const refreshAction = "vf-points-refresh";
unsigned accepted = 0, rejected = 0, publicAccepted = 0, publicRejected = 0, assertions = 0;
unsigned tables = 0, qtRows = 0, sweeps = 0, gates = 0, unavailable = 0, refreshSizes = 0;

void expect(bool ok, const std::string &message) {
    ++assertions;
    if (!ok) throw std::runtime_error(message);
}

std::string file(const std::string &name) {
    const std::string source = __FILE__;
    const auto path = source.substr(0, source.find_last_of("/\\") + 1) + "../../" + name;
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot read " + path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string fixture(const std::string &stem) {
    return file("analysis/fixtures/r7-z790-d-vf-" + stem + ".json");
}

Json parse(const std::string &text) { return capture_json::Parser(text).parse(); }
Json stringValue(const std::string &text) { Json v; v.kind = Json::String; v.text = text; return v; }
Json number(unsigned n) { Json v; v.kind = Json::Number; v.text = std::to_string(n); return v; }

BoardPanelResult base(const std::string &action) {
    BoardPanelResult result;
    result.board = "z790";
    result.pciVendor = 0x8086;
    result.action = action;
    return result;
}

BoardPanelResult decode(const Json &inputs, const std::string &action) {
    auto result = base(action);
    decodeR7Z790D(inputs, result);
    ++accepted;
    return result;
}

void reject(const Json &inputs, const std::string &action, const Edits *edits = nullptr,
            const std::string &board = "z790", std::uint16_t vendor = 0x8086) {
    auto result = base(action);
    result.board = board;
    result.pciVendor = vendor;
    try { decodeR7Z790D(inputs, result, edits); }
    catch (const std::invalid_argument &) {
        expect(result.fields.empty() && result.panelTextEdits.empty(), "Invalid capture published partial values");
        ++rejected;
        return;
    }
    throw std::runtime_error("Unexpectedly accepted invalid " + action);
}

std::size_t position(const BoardPanelResult &r, const std::string &key) {
    for (std::size_t i = 0; i < r.fields.size(); ++i) if (r.fields[i].control == key) return i;
    return r.fields.size();
}

const BoardPanelField &field(const BoardPanelResult &r, const std::string &key) {
    const auto n = position(r, key);
    expect(n < r.fields.size(), "Missing " + key + " from " + r.detail);
    return r.fields.at(n);
}

bool missing(const BoardPanelResult &r, const std::string &key) { return position(r, key) == r.fields.size(); }

void complete(const BoardPanelResult &r) {
    expect(!r.error && r.panelTextEdits.empty() && field(r, "capture_state").display == "complete", r.detail);
}

const Json &sourceScan(const Json &original, const std::string &stage, const std::string &domain, const char *origin) {
    for (const auto &s : original.at("enumerations").items)
        if (s.at("stage").text == stage && s.at("domain").text == domain && s.at("origin").text == origin) return s;
    throw std::runtime_error("Missing original " + stage + "/" + domain + "/" + origin);
}

Json sourceRefresh(const Json &menu, const Json &original, const std::string &domain) {
    auto in = parse(R"({"previous_rows":15,"list":{"points":[]}})");
    for (const auto *key : {"cpu", "pci_device", "source_build"}) in.members[key] = menu.at(key);
    in.members["domain"] = stringValue(domain);
    for (const auto &row : sourceScan(original, "refresh", domain, "list").at("points").items) {
        Json point = parse("{}");
        const auto &v = row.items;
        const bool hasLater = v[3].kind != Json::Null;
        point.members["busy"] = number(capture_json::uint(v[4], 64) - 1u - static_cast<unsigned>(hasLater));
        point.members["ready"] = v[2];
        if (hasLater) point.members["after_ready"] = v[3];
        in.members["list"].members["points"].items.push_back(point);
    }
    return in;
}

void checkScans(const BoardPanelResult &result, const Json &original, const std::string &stage, const std::string &domain) {
    for (const auto &s : original.at("enumerations").items) {
        if (s.at("stage").text != stage || s.at("domain").text != domain) continue;
        unsigned reads = 0;
        for (const auto &row : s.at("points").items) reads += capture_json::uint(row.items[4], 64);
        const std::string prefix = domain + "." + s.at("origin").text;
        expect(field(result, prefix + ".reads").raw == std::to_string(reads) &&
               field(result, prefix + ".rows").raw == std::to_string(s.at("native_returned_ratio_mv").items.size()),
               "Original response or return count differs at " + prefix);
        ++sweeps;
    }
}

void checkTable(const BoardPanelResult &result, const Json &original, const Json &table) {
    const std::string domain = table.at("domain").text, stage = table.at("stage").text;
    const auto &rows = table.at("rows").items;
    const auto &record = sourceScan(original, stage, domain, "list");
    expect(rows.size() == 15, "Unexpected fixed table size");
    const auto first = position(result, domain + ".listWidget.1");
    expect(position(result, domain + ".list.rows") < first, "List published before scan returned");
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &v = record.at("points").items[i].items;
        const std::string key = domain + ".listWidget." + std::to_string(i + 1);
        const auto &item = field(result, key);
        expect(position(result, key) == first + i && item.visible && item.raw == (v[3].kind == Json::Null ? v[2] : v[3]).text &&
               item.display == rows[i].text, "Original list row or consumed reply differs at " + key);
        ++qtRows;
    }
    expect(position(result, domain + ".selected_row") == first + rows.size() &&
           field(result, domain + ".selected_row").raw == table.at("selected_row").text, "Original list selection");
    if (stage == "menu") {
        expect(position(result, domain + ".menu.rows") < position(result, domain + ".title") &&
               position(result, domain + ".selected_row") < position(result, domain + ".window"), "Menu/window order");
    } else {
        expect(position(result, domain + ".show_me.1") < position(result, domain + ".cleared_rows") &&
               position(result, domain + ".cleared_rows") < position(result, domain + ".show_me.2") &&
               position(result, domain + ".show_me.2") < first, "Refresh publication order");
    }
    checkScans(result, original, stage, domain);
    ++tables;
}

void gateMatrix(const Json &input, const Json &original) {
    for (const auto &gate : original.at("typed_menu_gate_runs").items) {
        auto in = input;
        const auto &order = gate.at("original_probe_order").items;
        for (std::size_t i = 0; i < order.size(); ++i) {
            auto &capture = in.members[order[i].text];
            const auto &count = gate.at("typed_vector_row_counts").items[i];
            if (count.text == "0") capture = parse("{}");
            capture.members["menu"] = parse("{}");
            capture.members["menu"].members["returned_rows"] = count;
        }
        auto r = decode(in, menuAction);
        complete(r);
        std::vector<std::string> shown;
        for (const auto &f : r.fields)
            if (f.control == "core.window" || f.control == "ring.window") shown.push_back(f.control.substr(0, 4));
        const auto &expected = gate.at("shown_windows").items;
        expect(expected.size() == shown.size() && position(r, "core.menu.rows") < position(r, "ring.menu.rows"),
               "Original menu probe and window gating");
        for (std::size_t i = 0; i < expected.size(); ++i) expect(shown[i] == expected[i].text, "Gated window order");
        for (const auto &d : order) {
            expect(missing(r, d.text + ".menu.reads"), "A returned row count fabricated polling observations");
            if (missing(r, d.text + ".window"))
                expect(missing(r, d.text + ".selected_row") && missing(r, d.text + ".listWidget.1"), "Closed domain has a table");
        }
        ++gates;
    }
}

void verifyUnavailable(const Json &in, const std::string &key, const std::string &state) {
    const auto r = decode(in, refreshAction);
    const auto domain = in.at("domain").text;
    const std::string stateControl = "capture_state";
    const auto &status = field(r, stateControl);
    expect(status.display == state && status.raw == domain + ".list " + key &&
           field(r, domain + ".cleared_rows").raw == "15" && missing(r, domain + ".selected_row") &&
           missing(r, domain + ".listWidget.1"), "An unfinished scan published a partial list or selection");
    ++unavailable;
}

void truncatedRefresh(const Json &normal, bool afterReady) {
    const auto domain = normal.at("domain").text;
    for (std::size_t n = 0; n < 15; ++n) {
        auto in = normal;
        auto &points = in.members["list"].members["points"].items;
        const auto ready = points[n].at("ready");
        points.resize(n);
        const std::string point = "point " + std::to_string(n + 1);
        verifyUnavailable(in, point + " ready reply", "awaiting_capture");
        points.push_back(parse(R"({"busy":64})"));
        for (const auto *fault : {"timeout", "denied"}) {
            points.back().members["fault"] = stringValue(fault);
            verifyUnavailable(in, point + " ready reply", fault);
        }
        if (afterReady) {
            points.back().members["ready"] = ready;
            points.back().members.erase("fault");
            verifyUnavailable(in, point + " post-ready reply", "awaiting_capture");
            for (const auto *fault : {"timeout", "denied"}) {
                points.back().members["fault"] = stringValue(fault);
                verifyUnavailable(in, point + " post-ready reply", fault);
            }
        }
    }
    for (unsigned previous = 0; previous <= 15; ++previous) {
        auto in = normal;
        in.members["previous_rows"] = number(previous);
        const auto r = decode(in, refreshAction);
        complete(r);
        expect(field(r, domain + ".show_me.1").raw == std::to_string(previous) &&
               field(r, domain + ".show_me.2").raw == (previous ? "0" : "15") &&
               field(r, domain + ".cleared_rows").raw == std::to_string(previous ? previous : 15u) &&
               field(r, domain + ".selected_row").raw == (previous ? "0" : "-1"), "Two-pass Refresh state");
        for (unsigned i = 1; i <= 15; ++i)
            expect(field(r, domain + ".listWidget." + std::to_string(i)).visible == (previous != 0), "Final table visibility");
        ++refreshSizes;
    }
}

void originals(const Json &original, bool pe) {
    const auto menuInput = parse(fixture(pe ? "points-windows" : "points-linux")).at("inputs");
    const auto menu = decode(menuInput, menuAction);
    complete(menu);
    expect(menu.panel == "VF Points" && position(menu, "core.window") < position(menu, "ring.menu.rows") &&
           !field(menu, "ring.domain_selector").visible, "Menu domain order and hidden selector");
    expect(missing(menu, "core.constructor.reads") == !pe, "Edition-specific core constructor");
    if (pe) expect(position(menu, "core.constructor.rows") < position(menu, "core.list.rows"), "PE constructor order");
    for (const auto &table : original.at("publications").items) {
        if (table.at("stage").text == "menu") checkTable(menu, original, table);
        else {
            const auto domain = table.at("domain").text;
            const auto in = sourceRefresh(menuInput, original, domain);
            const auto refresh = decode(in, refreshAction);
            complete(refresh);
            expect(refresh.panel == (domain == "core" ? "vfpoints" : "vfpoints_ring"), "Wrong Refresh window class");
            checkTable(refresh, original, table);
            truncatedRefresh(in, pe || domain == "ring");
        }
    }
    gateMatrix(menuInput, original);
}

void boundaries() {
    const auto menu = parse(fixture("points-windows")).at("inputs");
    const auto ring = parse(fixture("refresh-ring")).at("inputs");
    const auto core = parse(fixture("refresh-core")).at("inputs");
    auto in = menu;
    in.members["ring"].members.erase("list");
    auto r = decode(in, menuAction);
    expect(field(r, "core.selected_row").raw == "0" && missing(r, "ring.selected_row") &&
           field(r, "capture_state").raw == "ring.list point 1 ready reply", "Lost already-published Core table");
    in = menu;
    in.members["core"].members.erase("constructor");
    r = decode(in, menuAction);
    expect(field(r, "capture_state").raw == "core.constructor point 1 ready reply" && missing(r, "core.list.reads") &&
           missing(r, "ring.menu.reads"), "PE published during the constructor probe");
    in = menu;
    in.members["core"].members["menu"] = parse(R"({"points":[]})");
    r = decode(in, menuAction);
    expect(field(r, "capture_state").raw == "core.menu point 1 ready reply" && missing(r, "core.title"),
           "Missing menu observation was interpreted as a closed domain");
    in = core;
    in.members.erase("list");
    r = decode(in, refreshAction);
    expect(field(r, "capture_state").raw == "core.list point 1 ready reply" && field(r, "core.cleared_rows").raw == "15",
           "Missing Refresh observation");
    in.members["previous_rows"] = number(0);
    r = decode(in, refreshAction);
    expect(field(r, "core.show_me.1").raw == "0" && missing(r, "core.show_me.2") &&
           missing(r, "core.cleared_rows") && missing(r, "core.selected_row"), "Unfinished first Refresh pass advanced");
    const Edits edits{{"listWidget", "4"}};
    reject(menu, menuAction, &edits);
    reject(core, refreshAction, &edits);
    reject(menu, "unknown");
    reject(menu, menuAction, nullptr, "w790");
    reject(menu, menuAction, nullptr, "z790", 0x1022);
    for (const auto &entry : std::map<std::string, Json>{{"cpu", stringValue("intel-06_8f")}, {"pci_device", number(0xa701)},
            {"source_build", stringValue("unknown")}, {"domain", stringValue("cache")}, {"previous_rows", number(16)},
            {"address", number(0)}, {"previous", parse("[]")}, {"list", parse("[]")}}) {
        in = ring;
        in.members[entry.first] = entry.second;
        reject(in, refreshAction);
    }
    for (const auto *value : {"null", "-1", "1.5", "\"1\""}) {
        in = core;
        in.members["previous_rows"] = parse(value);
        reject(in, refreshAction);
    }
    for (const auto &entry : std::map<std::string, Json>{{"core", parse("null")}, {"ring", parse(R"({"address":0})")},
            {"list", parse("{}")}}) {
        in = menu;
        in.members[entry.first] = entry.second;
        reject(in, menuAction);
    }
    for (const auto *bad : {R"({"menu":{"returned_rows":16}})", R"({"menu":{"returned_rows":0},"list":{"points":[]}})",
                            R"({"menu":{"returned_rows":1,"points":[]}})", R"({"constructor":{"points":[]}})"}) {
        in = menu;
        in.members["ring"] = parse(bad);
        reject(in, menuAction);
    }
    in = parse(fixture("points-linux")).at("inputs");
    in.members["core"].members["constructor"] = parse(R"({"points":[]})");
    reject(in, menuAction);
    for (const auto *bad : {R"({"busy":65})", R"({"fault":"other"})", R"({"after_ready":"0x00000020"})",
                            R"({"ready":"0x1234"})", R"({"ready":"0x00000g00"})", R"({"register":0})",
                            R"({"ready":"0x00000020","after_ready":"0x10200020"})",
                            R"({"ready":"0x00000020","after_ready":"0xefe00020"})",
                            R"({"ready":"0x00000020","after_ready":"0x00000020","fault":"timeout"})"}) {
        in = ring;
        in.members["list"].members["points"].items.back() = parse(bad);
        reject(in, refreshAction);
    }
    in = ring;
    in.members["list"].members["points"].items[5] = parse("{}");
    reject(in, refreshAction);
    in = core;
    in.members["list"].members["points"].items[0].members["after_ready"] = stringValue("0x00000030");
    reject(in, refreshAction);
    in = core;
    in.members["list"].members["points"].items.push_back(parse("{}"));
    reject(in, refreshAction);
}

void publicFixtures() {
    for (const auto *stem : {"points-linux", "points-windows", "refresh-core", "refresh-ring"}) {
        const auto text = fixture(stem);
        const auto root = parse(text);
        const auto direct = decode(root.at("inputs"), root.at("action").text);
        const auto published = decodeBoardPanelCapture(text);
        complete(published);
        expect(direct.panel == published.panel && direct.fields.size() == published.fields.size(), "Public panel or fields differ");
        for (std::size_t i = 0; i < direct.fields.size(); ++i) {
            const auto &a = direct.fields[i], &b = published.fields[i];
            expect(a.control == b.control && a.label == b.label && a.raw == b.raw &&
                   a.display == b.display && a.visible == b.visible, "Public field differs from source-verified table");
        }
        ++publicAccepted;
        const auto edit = simulateBoardPanelEdit(text, {{"listWidget", "3"}});
        expect(edit.error && edit.fields.empty() && edit.panelTextEdits.empty(), "Read-only public action accepted an edit");
        ++publicRejected;
    }
}

void compareStream() {
    for (std::string line; std::getline(std::cin, line);) {
        const auto r = decodeBoardPanelCapture(line);
        complete(r);
        for (const auto &f : r.fields)
            std::cout << f.control << '\t' << f.raw << '\t' << f.display << '\t' << f.visible << '\n';
        std::cout << "END\n";
    }
}
}

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--compare-stream") { compareStream(); return 0; }
        const bool direct = argc == 2 && std::string(argv[1]) == "--direct";
        expect(direct || argc == 1, "Unexpected VF Points test argument");
        const auto text = file("docs/validation/r7-z790-d-rea.json");
        const auto original = capture_json::Parser(text, 131072, 16384).parse();
        for (const auto &edition : original.at("editions").members) originals(edition.second, edition.first == "pe");
        expect(tables == 8 && qtRows == 120 && sweeps == 13 && gates == 8, "Original evidence count changed");
        boundaries();
        if (!direct) publicFixtures();
        std::cout << "direct_accepted=" << accepted << " direct_rejected=" << rejected
                  << " public_accepted=" << publicAccepted << " public_rejected=" << publicRejected
                  << " original_tables=" << tables << " original_qt_rows=" << qtRows << " original_scans=" << sweeps
                  << " original_gates=" << gates << " truncated_or_faulted=" << unavailable << " refresh_initial_sizes=" << refreshSizes
                  << " assertions=" << assertions << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
