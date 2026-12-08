// SPDX-License-Identifier: GPL-2.0-only
#include "../core/board_panel.h"
#include "../core/bounded_json.h"
#include "../core/r5_w890_b.h"
#include <array>
#include <cassert>
#include <iostream>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
using Four = std::array<std::string, 4>;
const Four labels{{"label_26","label_27","label_46","label_47"}};
const Four previous{{"prior26","prior27","prior46","prior47"}};
constexpr const char *boardRefresh = "board-ocp-refresh";
constexpr const char *boardApply = "board-ocp-apply";
constexpr const char *dialogApply = "vrm-vmin-apply";

Json json(const std::string &text) { return capture_json::Parser(text).parse(); }
const BoardPanelField *find(const BoardPanelResult &r, const std::string &name) {
    for (const auto &f : r.fields) if (f.control == name) return &f;
    return nullptr;
}
const BoardPanelField &get(const BoardPanelResult &r, const std::string &name) {
    const auto *p = find(r, name);
    assert(p);
    return *p;
}
BoardPanelResult run(const char *action, const Json &input, const Edits *overrides = nullptr) {
    BoardPanelResult result;
    result.action = action;
    decodeR5W890B(input, result, overrides);
    return result;
}
void expectLabels(const BoardPanelResult &r, const Four &values) {
    for (std::size_t i = 0; i < labels.size(); ++i) assert(get(r, labels[i]).display == values[i]);
}
Json board(unsigned status, bool apply) {
    auto data = json(R"({"b4_probe_status":0,"devices":[
        {"address":160,"selected_page":0,"words":[61731,1]},
        {"address":176,"selected_page":0,"words":[62277,62004]},
        {"address":180,"selected_page":0,"words":[62550,2]}],
        "prior_labels":["prior26","prior27","prior46","prior47"]})");
    data.members.at("b4_probe_status").text = std::to_string(status);
    auto &devices = data.members.at("devices").items;
    if ((status & 31u) != 0) {
        devices[1].members.at("address").text = "164";
        devices[2].members.at("address").text = "168";
    }
    if (apply) data.members["edits"] = json(R"({"lineEdit_14":"8193","lineEdit_15":"8194","lineEdit_22":"8195","lineEdit_23":"8196"})");
    return data;
}
Json mask(unsigned rejected) {
    auto result = json("[true,true,true,true]");
    for (unsigned i = 0; i < 4; ++i) if ((rejected & (1u << i)) != 0) result.items[i] = json("false");
    return result;
}
unsigned routesAndWords() {
    unsigned cases = 0;
    for (unsigned status = 0; status < 256; ++status) {
        const auto result = run(boardRefresh, board(status, false));
        const char *rail = (status & 31u) == 0 ? "0xb0" : "0xa4";
        assert(get(result, "ocp_read_1").label == std::string(rail) + " / 0x46 page 1");
        expectLabels(result, {{"291","62004","837","1110"}});
        ++cases;
    }
    for (unsigned hi = 0; hi < 16; ++hi) {
        for (unsigned lo : {0u, 1u, 0xbffu, 0xc00u, 0xfffu}) {
            const auto value = std::to_string((hi << 12) | lo);
            auto input = board(0, false);
            for (auto &d : input.members.at("devices").items)
                for (auto &w : d.members.at("words").items) w.text = value;
            const auto low = std::to_string(lo);
            expectLabels(run(boardRefresh, input), {{low,value,low,low}});
            ++cases;
        }
    }
    return cases;
}
unsigned writesAndSelection() {
    unsigned cases = 0;
    for (unsigned status : {0u, 1u}) {
        for (unsigned rejected = 0; rejected < 16; ++rejected) {
            auto input = board(status, true);
            input.members["write_accepted"] = mask(rejected);
            const auto r = run(boardApply, input);
            const Four prior{{"291","62004","837","1110"}}, next{{"1","8194","3","4"}};
            for (unsigned i = 0; i < 4; ++i)
                assert(get(r, labels[i]).display == ((rejected & (1u << i)) != 0 ? prior[i] : next[i]));
            assert(r.panelTextEdits.size() == 4 && get(r, "QMessageBox").display == "Applied!");
            ++cases;
        }
    }
    auto one = board(0, true);
    const Edits edits{{"lineEdit_14",""},{"lineEdit_15","9028"},{"lineEdit_22",""},{"lineEdit_23",""}};
    one.members["write_select_accepted"] = mask(2);
    expectLabels(run(boardApply, one, &edits), {{"291","62004","836","1110"}});
    const Edits invalid{{"lineEdit_14","-1"},{"lineEdit_15","65537"},{"lineEdit_22","4294967295"},{"lineEdit_23","4294967296"}};
    expectLabels(run(boardApply, board(0, true), &invalid), {{"0","1","4095","0"}});
    one = board(0, false);
    one.members["read_select_accepted"] = mask(2);
    expectLabels(run(boardRefresh, one), {{"291","62277","837","1110"}});
    one.members["read_select_accepted"] = mask(4);
    expectLabels(run(boardRefresh, one), {{"291","62004","564","1110"}});
    // After a successful isolated FIVRA edit page 1 is selected. Capture a
    // page 0 selection by a preceding voltage callback ahead of the OCP reads.
    one = board(0,true);
    one.members["read_select_accepted"] = mask(2);
    expectLabels(run(boardApply, one, &edits), {{"291","9028","837","1110"}});
    one.members["refresh_entry_pages"] = json("[0,0,0]");
    expectLabels(run(boardApply, one, &edits), {{"291","62277","837","1110"}});
    return cases + 6;
}
unsigned cutsAndPolling() {
    unsigned cases = 0;
    for (unsigned status : {0u, 1u}) {
        for (bool apply : {false, true}) {
            for (unsigned row = 0; row < 4; ++row) {
                for (unsigned reg : {4u,5u}) {
                    auto input = board(status, apply);
                    input.members["read_cut"] = json("{\"row\":" + std::to_string(row) + ",\"register\":" + std::to_string(reg) + "}");
                    const auto r = run(apply ? boardApply : boardRefresh, input);
                    expectLabels(r, previous);
                    assert(get(r,"ec_gate").display == "0" && get(r,"outcome").display == "capture-ended-before-EC-data-" + std::to_string(reg));
                    assert((find(r,"QMessageBox") != nullptr) == apply);
                    assert(!find(r,"ocp_read_" + std::to_string(row)));
                    assert((find(r,"ocp_low_" + std::to_string(row)) != nullptr) == (reg == 5));
                    ++cases;
                }
            }
        }
    }
    auto missing = board(0, false);
    missing.members["missing_b0_voltage"] = json("true");
    const auto stopped = run(boardRefresh, missing);
    expectLabels(stopped, previous);
    assert(!find(stopped,"ocp_read_0") && get(stopped,"selected_0xb0").display == "1");
    assert(get(stopped,"outcome").display == "capture-ended-before-B0-voltage-block");
    ++cases;
    for (bool accepted : {false,true}) {
        for (unsigned oldPage : {0u,1u}) {
            auto cut = board(0x40,true);
            cut.members["missing_b0_voltage"] = json("true");
            cut.members["b0_voltage_select_accepted"] = json(accepted ? "true" : "false");
            // Keeping all four writes puts B0 on page zero. Letting FIVRA be
            // the last nonempty B0 edit leaves it on page one before refresh.
            if (oldPage == 1) cut.members.at("edits").members.at("lineEdit_22").text.clear();
            const auto r = run(boardApply,cut);
            const auto page = std::to_string(accepted ? 1u : oldPage);
            assert(get(r,"selected_0xb0").display == page);
            assert(get(r,"b0_voltage_read").label == "0xb0 / 0xcd page " + page);
            assert(get(r,"b0_voltage_read").raw == "00 00 00 20");
            assert(get(r,"QMessageBox").display == "Applied!" && get(r,"ec_gate").display == "0");
            assert(!find(r,"ocp_read_0"));
            expectLabels(r,previous);
            ++cases;
        }
    }
    for (unsigned row = 0; row < 4; ++row) {
        for (unsigned busy : {0u,1u,49u,50u,51u,52u,100u}) {
            auto input = board(0, false);
            auto counter = json("[0,0,0,0]");
            counter.items[row].text = std::to_string(busy);
            input.members["busy_polls"] = counter;
            const auto r = run(boardRefresh, input);
            const std::string pollControl = "ocp_poll_" + std::to_string(row);
            const auto &f = get(r, pollControl);
            assert(f.raw == (busy == 50 ? "2" : "1"));
            assert(f.display == std::to_string(busy < 50 ? busy + 1 : 52));
            expectLabels(r, {{"291","62004","837","1110"}});
            ++cases;
        }
    }
    return cases;
}
Json vmin(const char *button, const char *edit, const char *value) {
    auto in = json(R"({"button":"","edits":{},"base_selected_page":0,"base_vout_mode":24,"base_words":[17,34],"b4_probe_status":0})");
    in.members.at("button").text = button;
    auto text = json("\"\"");
    text.text = value;
    in.members.at("edits").members[edit] = text;
    return in;
}
unsigned vminWindow() {
    struct Row {const char *button, *edit, *address; unsigned page;};
    const Row rows[] = {{"pushButton_4","lineEdit_10","0xa4",0},{"pushButton_2","lineEdit_4","0xa4",1},
                        {"pushButton_3","lineEdit_7","0xa8",0}};
    unsigned cases = 0;
    for (const auto &row : rows) {
        for (unsigned status : {0u,1u}) {
            for (const char *value : {"","1000","901","bad","4294967295"}) {
                for (unsigned reject = 0; reject < 4; ++reject) {
                    auto input = vmin(row.button,row.edit,value);
                    input.members.at("b4_probe_status").text = std::to_string(status);
                    input.members.at("base_selected_page").text = std::to_string(1 - row.page);
                    input.members["select_accepted"] = json((reject & 1u) ? "false" : "true");
                    input.members["word_accepted"] = json((reject & 2u) ? "false" : "true");
                    const auto r = run(dialogApply, input);
                    assert(r.panelTextEdits.size() == 1 && r.panelTextEdits.front().control == row.edit);
                    assert(get(r,"refresh_address").display == row.address && !find(r,"vrm_refresh"));
                    std::array<unsigned, 2> words{{17,34}};
                    const bool use = *value != '\0';
                    const std::string text(value);
                    if (use && (reject & 2u) == 0)
                        words[(reject & 1u) ? 1 - row.page : row.page] = text == "1000" ? 256u : text == "901" ? 230u : 0u;
                    assert((find(r,"vmin_word") != nullptr) == use);
                    assert(get(r,"base_word_0").display == std::to_string(words[0]) && get(r,"base_word_1").display == std::to_string(words[1]));
                    ++cases;
                }
            }
        }
    }
    return cases;
}
unsigned malformed() {
    unsigned cases = 0;
    const auto rejected = [&](const char *action, const Json &data, const Edits *edits = nullptr) {
        try { run(action,data,edits); }
        catch (const std::invalid_argument &) { ++cases; return; }
        assert(false);
    };
    for (const char *name : {"devices","b4_probe_status","prior_labels","edits"}) {
        auto a = board(0,true); a.members.erase(name); rejected(boardApply,a);
    }
    for (unsigned i = 0; i < 3; ++i) {
        auto a = board(1,false); a.members.at("devices").items[i].members.at("address").text = "180"; rejected(boardRefresh,a);
    }
    for (const char *name : {"read_select_accepted","write_select_accepted","write_accepted","busy_polls"}) {
        auto a = board(0,true); a.members[name] = json("[1,2,3]"); rejected(boardApply,a);
    }
    auto a = board(1,false); a.members["missing_b0_voltage"] = json("true"); rejected(boardRefresh,a);
    a = board(0,false); a.members["read_cut"] = json(R"({"row":4,"register":4})"); rejected(boardRefresh,a);
    a = board(0,false); a.members["read_cut"] = json(R"({"row":1,"register":3})"); rejected(boardRefresh,a);
    a = board(0,false); a.members["refresh_entry_pages"] = json("[0,0,0]"); rejected(boardRefresh,a);
    a = board(0,true); a.members["refresh_entry_pages"] = json("[0,2,0]"); rejected(boardApply,a);
    a = board(0,false); a.members["b0_voltage_select_accepted"] = json("false"); rejected(boardRefresh,a);
    a.members["missing_b0_voltage"] = json("true"); a.members.at("b0_voltage_select_accepted") = json("0"); rejected(boardRefresh,a);
    auto v = vmin("pushButton_2","lineEdit_4","901"); v.members.at("button").text = "pushButton_6"; rejected(dialogApply,v);
    v = vmin("pushButton_2","lineEdit_10","901"); rejected(dialogApply,v);
    v = vmin("pushButton_2","lineEdit_4","901"); v.members["independent_refresh"] = json("{}"); rejected(dialogApply,v);
    Edits wrong{{"lineEdit_10","1"}}; v = vmin("pushButton_2","lineEdit_4","901"); rejected(dialogApply,v,&wrong);
    return cases;
}
}

int main() {
    const auto routes = routesAndWords(), writes = writesAndSelection(), cuts = cutsAndPolling();
    const auto vminCases = vminWindow(), invalid = malformed();
    std::cout << "W890 OCP and independent VMin: " << routes << " routes/words, " << writes << " writes, "
              << cuts << " capture limits/polls, " << vminCases << " independent VMin, "
              << invalid << " invalid; " << routes+writes+cuts+vminCases+invalid << " total\n";
}
