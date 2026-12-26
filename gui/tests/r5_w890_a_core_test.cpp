// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r5_w890_a.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;

namespace {
unsigned cases = 0;
Json parse(const std::string &text) { return capture_json::Parser(text, BoardPanelCaptureMaxBytes).parse(); }

Json fixture(const std::string &name) {
    const std::string path = __FILE__;
    const auto dir = path.substr(0, path.find_last_of("/\\") + 1);
    std::ifstream in(dir + "../../analysis/fixtures/board-w890-vrm-mc-" + name + ".json", std::ios::binary);
    assert(in.is_open());
    return parse({std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()}).at("inputs");
}

BoardPanelResult simulate(const Json &input, const Edits *override = nullptr) {
    ++cases;
    BoardPanelResult result;
    decodeR5W890A(input, result, override);
    return result;
}

void rejected(const Json &input, const Edits *override = nullptr) {
    try { simulate(input, override); }
    catch (const std::invalid_argument &) { return; }
    assert(false);
}

const BoardPanelField *find(const BoardPanelResult &result, const std::string &name) {
    const auto it = std::find_if(result.fields.begin(), result.fields.end(),
                                 [&](const BoardPanelField &f) { return f.control == name; });
    return it == result.fields.end() ? nullptr : &*it;
}

std::string raw(const BoardPanelResult &result, const std::string &name) {
    const auto *f = find(result, name);
    assert(f);
    return f->raw;
}

Json normal(unsigned row) {
    static const auto source = fixture("apply");
    auto input = source;
    if (row) {
        input.members["row"] = parse("1");
        input.members["edits"] = parse(R"({"lineEdit_16":"500","lineEdit_17":"1200","lineEdit_18":"1.25"})");
        input.members["combos"] = parse(R"({"comboBox_21":3,"comboBox_22":0,"comboBox_23":2,"comboBox_24":10})");
        input.members["base_0x80"].members["selected_page"] = parse("0");
        input.members["base_0x80"].members["vout_exponent"] = parse("-9");
    }
    return input;
}

void fixtureCases() {
    const auto good = simulate(normal(0));
    assert(good.panel == "w890_vrm_module" && good.w890McRow == 0 && good.w890McEdits.size() == 7);
    assert(raw(good, "mc_write_address") == "128" && raw(good, "mc_refresh_address") == "172");
    assert(raw(good, "mc_base_page_0") == "320,384,64,2,1,233" && raw(good, "mc_base_page_1") == "20,21,22,23,24,25");
    assert(find(good, "pushButton_6")->display == "Applied!" && raw(good, "mc_refresh_state") == "complete");
    assert(raw(good, "comboBox_19") == "4" && raw(good, "comboBox_20") == "3");
    assert(raw(good, "comboBox_23") == "6" && raw(good, "comboBox_24") == "11");
    const auto shortRead = simulate(fixture("apply-short"));
    assert(shortRead.w890McRow == 1 && shortRead.w890McEdits.at("lineEdit_17") == "bad");
    assert(raw(shortRead, "mc_base_page_0") == "10,0,12,13,14,15");
    assert(raw(shortRead, "mc_base_page_1") == "20,21,1022,65535,1,25");
    assert(raw(shortRead, "mc_gate_after_writes") == "0" && raw(shortRead, "mc_write_dvid") == "162");
    assert(find(shortRead, "pushButton_5")->display == "Applied!" && raw(shortRead, "mc_refresh_state") == "short-block");
    assert(raw(shortRead, "mc_refresh_gate") == "0" && !find(good, "mc_refresh_gate"));
    assert(!find(shortRead, "comboBox_19") && !find(shortRead, "comboBox_23") && !find(shortRead, "mc_write_vmin"));
}

void numericCases() {
    const std::pair<const char *, unsigned> loadline[] = {
        {"1.25",64}, {"-0.125",65530}, {"19.98",1022}, {"20",1022}, {"bad",0}, {"nan",0}, {"+nan",0},
        {"-inf",0}, {"INF",1022}, {"-1e309",0}, {"1e309",1022}, {"0x1p2",0}, {"-1e100",0},
        {"1,25",0}, {"\xe2\x88\x92" "1.25",65472}, {" 1.5\xc2\xa0",76}, {"1e\xe2\x88\x92" "1",5},
        {".5",25}, {"1.",51}, {"1e-999",0}, {"infinity",0}, {"1e",0}, {"12 3",0}
    };
    for (const auto &test : loadline) {
        Edits edit{{"lineEdit_15", test.first}};
        const auto actual = raw(simulate(normal(0), &edit), "mc_write_loadline");
        if (actual != std::to_string(test.second)) std::cerr << "load line '" << test.first << "' returned " << actual << '\n';
        assert(actual == std::to_string(test.second));
    }
    const std::pair<const char *, unsigned> voltage[] = {
        {"1000",256}, {"  +1250 ",320}, {"4294967295",0}, {"bad",0}, {"-1250",0}, {"256000",0}, {"1001",256},
        {"4294966296",65280}, {"4294967296",0}, {"1250.1",0}, {"\xc2\xa0" "2125",544}
    };
    for (const auto &test : voltage) {
        Edits edit{{"lineEdit_13", test.first}};
        assert(raw(simulate(normal(0), &edit), "mc_write_vmin") == std::to_string(test.second));
    }
    for (unsigned row = 0; row <= 1; ++row) {
        const auto names = w890McControlNames(row);
        for (unsigned mask = 0; mask < 8; ++mask) {
            Edits edits;
            for (unsigned i = 0; i < 3; ++i) edits[names[i]] = (mask & (1u << i)) ? "abc" : "";
            const auto result = simulate(normal(row), &edits);
            const char *controls[] = {"mc_write_vmin","mc_write_vmax","mc_write_loadline"};
            for (unsigned i = 0; i < 3; ++i) {
                if (mask & (1u << i)) assert(raw(result, controls[i]) == "0");
                else assert(!find(result, controls[i]));
            }
            assert(find(result, "mc_write_dvid"));
        }
        for (int up = -1; up <= 15; ++up) for (int down = -1; down <= 15; ++down) {
            Edits edit{{names[5], std::to_string(up)}, {names[6], std::to_string(down)}};
            const auto result = simulate(normal(row), &edit);
            const auto first = up < 0 ? 15 : up;
            const auto second = down < 0 ? 15 : down;
            assert(raw(result, "mc_write_dvid") == std::to_string(first + 16 * second));
            assert(raw(result, "comboBox_19") == "4" && raw(result, "comboBox_23") == "6");
        }
        for (int index : {-1, 0, 1, 3, 6}) {
            auto input = normal(row);
            auto &combos = input.members.at("combos").members;
            combos[names[3]].text = std::to_string(index);
            combos[names[4]].text = std::to_string(index);
            const auto result = simulate(input);
            assert(raw(result,"mc_write_iout") == std::to_string(index < 0 ? 65535 : std::min(index, 3)));
            assert(raw(result,"mc_write_temp") == std::to_string(index < 0 ? 65535 : std::min(index, 1)));
        }
    }
}

void refusalCases() {
    constexpr std::array<const char *,6> names{{"vmin","vmax","loadline","iout","temp","dvid"}};
    for (unsigned row = 0; row <= 1; ++row) {
        const auto pristine = normal(row);
        for (std::size_t f = 0; f < names.size(); ++f) for (const std::string op : {"stop","select","data","clear","restore"}) {
            if (op == "clear" && f < 2) continue;
            auto input = pristine;
            input.members["base_0x80"].members["reject"] = parse("{\"" + op + "\":[\"" + names[f] + "\"]}");
            const auto result = simulate(input);
            const auto *field = find(result, std::string("mc_write_") + names[f]);
            assert(field && field->display.find(" refused") != std::string::npos);
            assert(raw(result, "mc_refresh_state") == "complete");
            assert(raw(result, "mc_gate_after_writes") == (op == "restore" && f == 5 ? "0" : "2"));
            if (f == 0 && op == "select") {
                assert(raw(result, "mc_base_page_0") == (row ? "256,11,12,13,14,15" : "10,384,64,2,1,233"));
                assert(raw(result, "mc_base_page_1") == (row ? "20,614,64,3,0,162" : "320,21,22,23,24,25"));
            }
        }
        auto all = pristine;
        auto &base = all.members["base_0x80"];
        auto reject = parse("{}");
        for (const std::string op : {"stop","select","data","restore"})
            reject.members[op] = parse(R"(["vmin","vmax","loadline","iout","temp","dvid"])");
        reject.members["clear"] = parse(R"(["loadline","iout","temp","dvid"])");
        base.members["reject"] = reject;
        base.members["initial_gate"] = parse("165");
        const auto result = simulate(all);
        assert(raw(result,"mc_base_page_0") == "10,11,12,13,14,15" && raw(result,"mc_base_page_1") == "20,21,22,23,24,25");
        assert(raw(result,"mc_gate_after_writes") == "165" && find(result, row ? "pushButton_5" : "pushButton_6"));
    }
}

void shortAndInvalidCases() {
    auto input = normal(0);
    auto &ec = input.members["refresh_0xac"] = fixture("ec-refresh");
    auto &events = ec.members["ec_trace"].members["transactions"].items;
    const auto full = events;
    const auto complete = simulate(input);
    assert(raw(complete, "mc_refresh_state") == "complete" && raw(complete, "mc_refresh_gate") == "2");
    for (std::size_t i = 0; i < full.size(); ++i) {
        events.assign(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(i));
        rejected(input); // A missing trace event is distinct from a returned short block.
        if (full[i].at("op").text != "read-block") continue;
        for (unsigned len = 0; len < 4; ++len) {
            events.resize(i);
            events.push_back(full[i]);
            events.back().members["bytes"].items.resize(len);
            const auto result = simulate(input);
            assert(raw(result,"mc_refresh_state") == "short-block" && !find(result,"comboBox_17"));
            assert(raw(result,"mc_refresh_gate") == "0");
            assert(raw(result, "mc_base_page_0") == "320,384,64,2,1,233" && find(result, "pushButton_6"));
            events.push_back(full.back());
            rejected(input);
        }
    }
    const auto good = normal(0);
    for (const Edits &bad : {Edits{{"comboBox_23","0"}}, Edits{{"comboBox_17","4"}},
                             Edits{{"comboBox_18","-2"}}, Edits{{"comboBox_19","16"}}, Edits{{"comboBox_20","1.5"}}})
        rejected(good, &bad);
    for (const std::string policy : {R"({"select":["typo"]})", R"({"clear":["vmin"]})", R"({"data":["temp","temp"]})"}) {
        auto bad = good;
        bad.members["base_0x80"].members["reject"] = parse(policy);
        rejected(bad);
    }
    auto wrongSource = good;
    wrongSource.members["refresh_0xac"].members["selector"] = parse("1934");
    rejected(wrongSource);
}
}

int main() {
    fixtureCases();
    numericCases();
    refusalCases();
    shortAndInvalidCases();
    std::cout << "W890 MC Apply simulated cases: " << cases << '\n';
}
