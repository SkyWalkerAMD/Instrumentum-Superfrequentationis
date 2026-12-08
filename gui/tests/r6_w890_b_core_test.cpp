// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r6_w890_b.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>

using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;

namespace {
unsigned cases = 0;
bool printCases = false;
bool expectingRejection = false;
Json parse(const std::string &text) { return capture_json::Parser(text, BoardPanelCaptureMaxBytes).parse(); }

std::string quote(const std::string &s) {
    std::string out = "\"";
    const char *hex = "0123456789abcdef";
    for (const char raw : s) {
        const auto c = static_cast<unsigned char>(raw);
        if (c == '"' || c == '\\') { out += '\\'; out += static_cast<char>(c); }
        else if (c < 32) { out += "\\u00"; out += hex[c >> 4]; out += hex[c & 15]; }
        else out += static_cast<char>(c);
    }
    return out + '"';
}

std::string serialise(const Json &j) {
    if (j.kind == Json::String) return quote(j.text);
    if (j.kind == Json::Null) return "null";
    if (j.kind == Json::Number || j.kind == Json::Boolean) return j.text;
    const bool object = j.kind == Json::Object;
    std::string text;
    if (object) {
        for (const auto &p : j.members) {
            if (!text.empty()) text += ',';
            text += quote(p.first) + ":" + serialise(p.second);
        }
    } else {
        for (const auto &v : j.items) {
            if (!text.empty()) text += ',';
            text += serialise(v);
        }
    }
    return (object ? "{" : "[") + text + (object ? "}" : "]");
}

Json fixture(const std::string &name) {
    const std::string path = __FILE__;
    std::ifstream in(path.substr(0, path.find_last_of("/\\") + 1) +
                     "../../analysis/fixtures/r6-w890-rail-" + name + ".json", std::ios::binary);
    assert(in.is_open());
    return parse({std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()}).at("inputs");
}

BoardPanelResult run(const Json &input, const Edits *overrides = nullptr) {
    ++cases;
    if (printCases) {
        std::string edits;
        if (overrides) for (const auto &e : *overrides) {
            if (!edits.empty()) edits += ',';
            edits += quote(e.first) + ":" + quote(e.second);
        }
        std::cout << "[" << serialise(input) << ",{" << edits << "},"
                  << (expectingRejection ? "true" : "false") << "]\n";
    }
    BoardPanelResult r;
    decodeR6W890B(input, r, overrides);
    return r;
}

void reject(const Json &input, const Edits *overrides = nullptr) {
    expectingRejection = true;
    try { run(input, overrides); }
    catch (const std::invalid_argument &) { expectingRejection = false; return; }
    assert(false);
}

const BoardPanelField &field(const BoardPanelResult &r, const std::string &name) {
    const auto it = std::find_if(r.fields.begin(), r.fields.end(),
                                 [&](const BoardPanelField &f) { return f.control == name; });
    assert(it != r.fields.end());
    return *it;
}

std::string widget(const char *base, unsigned index) {
    return index == 1 ? base : std::string(base) + "_" + std::to_string(index);
}

struct Rail { const char *name; unsigned edit, combo, address, page; };
constexpr std::array<Rail, 4> rails{{{"vcore",1,1,160,0}, {"faon",10,13,128,0},
                                     {"ehv",7,9,128,0}, {"fivra",4,5,128,1}}};

Json input(const Rail &rail) {
    static const auto normal = fixture("apply");
    auto j = normal;
    j.members["rail"].text = rail.name;
    j.members["initial_write_page"] = parse(std::to_string(1 - rail.page));
    auto &edits = j.members["edits"].members;
    auto &combos = j.members["combos"].members;
    edits.clear(); combos.clear();
    for (unsigned i = 0; i < 3; ++i)
        edits[widget("lineEdit", rail.edit + i)] = normal.at("edits").at(widget("lineEdit", 10 + i).c_str());
    for (unsigned i = 0; i < 4; ++i)
        combos[widget("comboBox", rail.combo + i)] = normal.at("combos").at(widget("comboBox", 13 + i).c_str());
    return j;
}

void fixtures() {
    const auto complete = run(fixture("apply"));
    assert(complete.panel == "w890_vrm_module" && complete.panelTextEdits.size() == 7);
    assert(field(complete, "pushButton_4").display == "Applied!" && field(complete, "rail_published").raw == "42");
    assert(field(complete, "rail_write_vmin").raw == "256" && field(complete, "lineEdit_10").display == "500");
    assert(field(complete, "comboBox_15").raw == "4" && field(complete, "rail_refresh_transfers").raw == "76");
    const auto shortResult = run(fixture("short"));
    assert(field(shortResult, "rail_published").raw == "21" && field(shortResult, "rail_refresh_transfers").raw == "44");
    assert(field(shortResult, "rail_outcome").raw == "vector-range-error");
    assert(field(shortResult, "lineEdit_7").display == "700" && field(shortResult, "lineEdit_13").display == "old MC0");
    assert(field(shortResult, "rail_gate_after_refresh").raw == "0");
    const auto modes = run(fixture("modes"));
    assert(field(modes, "rail_base_exponent").raw == "-9" && field(modes, "rail_vcore_read_exponent").raw == "-7");
    assert(field(modes, "rail_write_vmin").raw == "256" && field(modes, "lineEdit").display == "500");
    assert(field(modes, "lineEdit_2").display == "1000" && field(modes, "rail_published").raw == "42");
}

unsigned setters(std::size_t transfers) {
    return (transfers >= 14 ? 7u : 0u) + (transfers >= 38 ? 14u : 0u) +
           (transfers >= 52 ? 7u : 0u) + (transfers >= 76 ? 14u : 0u);
}

void prefixes(const Rail &rail) {
    auto j = input(rail);
    auto &events = j.members["refresh_trace"].items;
    const auto all = events;
    for (std::size_t n = 0; n < all.size(); ++n) {
        events.assign(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(n));
        const auto partial = run(j);
        assert(field(partial, "rail_published").raw == std::to_string(setters(n)));
        assert(field(partial, "rail_outcome").raw == "capture-ended");
        if (all[n].at("op").text != "read-block") continue;
        events.push_back(all[n]);
        for (std::size_t len = 0; len < 4; ++len) {
            events.back() = all[n];
            events.back().members["bytes"].items.resize(len);
            const auto shortBlock = run(j);
            assert(field(shortBlock, "rail_published").raw == std::to_string(setters(n + 1)));
            assert(field(shortBlock, "rail_outcome").raw == "vector-range-error");
        }
    }
}

void writes(const Rail &rail) {
    auto j = input(rail);
    for (unsigned op = 0; op < 28; ++op) {
        j.members["refused_transfers"] = parse("[" + std::to_string(op) + "]");
        const auto r = run(j);
        assert(field(r, "rail_final_page").raw == std::to_string(rail.page));
        assert(field(r, "rail_gate_after_apply").raw == (op == 27 ? "0" : "2"));
        assert(field(r, "rail_published").raw == "42" && field(r, "rail_apply_transfers").raw == "28");
        const auto &trace = field(r, "rail_apply_trace").raw;
        assert(std::count(trace.begin(), trace.end(), ';') == 27);
        if (op == 1) {
            const auto old = std::to_string(rail.address) + "," + std::to_string(1 - rail.page) + ",vmin,256";
            assert(field(r, "rail_registers").raw.find(old) != std::string::npos);
        }
        if (op == 2) assert(field(r, "rail_registers").raw.find("vmin") == std::string::npos);
    }
    j.members["refused_transfers"] = parse("[]");
    for (unsigned mask = 0; mask < 8; ++mask) {
        Edits edits;
        if (!(mask & 1)) edits[widget("lineEdit", rail.edit)] = "";
        if (!(mask & 2)) edits[widget("lineEdit", rail.edit + 1)] = "";
        if (!(mask & 4)) edits[widget("lineEdit", rail.edit + 2)] = "";
        const auto r = run(j, &edits);
        assert(field(r, "rail_apply_transfers").raw == std::to_string(15 + (mask & 1 ? 4 : 0) +
                                                                           (mask & 2 ? 4 : 0) + (mask & 4 ? 5 : 0)));
    }
    for (unsigned low = 0; low < 32; ++low) {
        const unsigned modeByte = 0xe0u | low;
        j.members["mode_reply_at_80"] = parse(std::to_string(modeByte));
        const auto r = run(j);
        assert(field(r, "rail_base_exponent").raw == std::to_string(static_cast<int>(low) - 32));
        assert(field(r, "rail_write_address").raw == std::to_string(rail.address));
        assert(field(r, "lineEdit_10").display == "500" && field(r, "lineEdit_4").display == "125");
    }
    j.members.erase("mode_reply_at_80");
    j.members["constructor_modes_at_80"] = parse("[249,247,246,248]");
    const auto split = run(j);
    const char *expected = rail.address == 160 ? "64" : rail.edit == 7 ? "512" : "256";
    assert(field(split, "rail_constructor_modes").raw == "249,247,246,248");
    assert(field(split, "rail_write_vmin").raw == expected && field(split, "lineEdit").display == "500");
}

void invalid() {
    const auto src = input(rails[0]);
    for (const char *key : {"rail","edits","combos","mode_reply_at_80","initial_write_page","initial_gate",
                            "initial_registers","refused_transfers","refresh_modes","refresh_trace"}) {
        auto j = src;
        j.members.erase(key);
        reject(j);
    }
    for (const Edits &bad : {Edits{{"lineEdit_10","500"}}, Edits{{"comboBox","4"}},
                             Edits{{"comboBox_3","1.5"}}, Edits{{"comboBox_4","-2"}}}) reject(src, &bad);
    for (const auto &entry : std::map<std::string, std::string>{
             {"rail", "\"mc0\""}, {"initial_registers","[[164,0,\"vmin\",1]]"},
             {"refused_transfers","[1,1]"}, {"refresh_modes","[0,0,0,256,0]"},
             {"prior_controls","{\"lineEdit_33\":\"old\"}"}}) {
        auto j = src;
        j.members[entry.first] = parse(entry.second);
        reject(j);
    }
    auto j = src;
    j.members["refresh_trace"].items[5].members["bytes"].items.clear();
    reject(j);
    j = src;
    j.members["refresh_trace"].items[13].members["value"] = parse("1");
    reject(j);
    j = src;
    auto &events = j.members["refresh_trace"].items;
    events.resize(6);
    events.back().members["bytes"] = parse("[512]");
    reject(j);
    j = src;
    j.members["constructor_modes_at_80"] = parse("[249,247,246,248]");
    reject(j);
    j.members.erase("mode_reply_at_80");
    j.members["constructor_modes_at_80"].items.pop_back();
    reject(j);
    j.members["constructor_modes_at_80"] = parse("[249,247,246,256]");
    reject(j);
}
}

int main(int argc, char **argv) {
    if (argc == 2 && std::string(argv[1]) == "--fields") {
        std::string line;
        while (std::getline(std::cin, line)) {
            const auto &r = run(parse(line).at("inputs"));
            std::cout << "{\"fields\":[";
            bool first = true;
            for (const auto &f : r.fields) {
                if (!first) std::cout << ',';
                std::cout << "{\"control\":" << quote(f.control) << ",\"label\":" << quote(f.label)
                          << ",\"raw\":" << quote(f.raw) << ",\"display\":" << quote(f.display) << '}';
                first = false;
            }
            std::cout << "]}" << std::endl;
        }
        return 0;
    }
    printCases = argc == 2 && std::string(argv[1]) == "--case-inputs";
    if (argc != 1 && !printCases) return 2;
    fixtures();
    for (const auto &rail : rails) {
        writes(rail);
        prefixes(rail);
    }
    invalid();
    if (!printCases) std::cout << cases << " W890 independent rail button simulations\n";
}
