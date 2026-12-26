// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_w890_a.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {
using namespace octool::core;
using capture_json::Json;
using capture_json::uint;

const char *const boardAction = "board-vcore1-refresh";
const char *const railAction = "vrm-rail-refresh";
const char *const labels[] = {"label_8", "label_9", "label_10", "label_11", "label_12", "label_18"};
unsigned boardCases = 0, railCases = 0, independentInputs = 0, rejected = 0, publicCases = 0;
unsigned comparedSetters = 0, retainedRailControls = 0;

std::string readFile(const std::string &relative) {
    const std::string path = __FILE__;
    std::ifstream file(path.substr(0, path.find_last_of("/\\") + 1) + "../../" + relative, std::ios::binary);
    assert(file.is_open());
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::string fixture(const char *suffix) {
    return readFile(std::string("analysis/fixtures/r7-w890-a-") + suffix + ".json");
}

Json number(unsigned n) {
    Json v;
    v.kind = Json::Number;
    v.text = std::to_string(n);
    return v;
}

const BoardPanelField &field(const BoardPanelResult &r, const std::string &key) {
    const auto entry = std::find_if(r.fields.begin(), r.fields.end(),
                                    [&](const BoardPanelField &f) { return f.control == key; });
    assert(entry != r.fields.end());
    return *entry;
}

BoardPanelResult run(const char *action, const Json &input) {
    BoardPanelResult r;
    r.action = action;
    r.board = "w890";
    r.pciVendor = 0x8086;
    decodeR7W890A(input, r);
    assert(!r.error && r.panelTextEdits.empty());
    return r;
}

void board(const Json &base, const Json &evidence) {
    for (const auto &row : evidence.at("matched_cases").items) {
        auto input = base;
        input.members["b4_probe_status"] = row.at("probe_status");
        input.members["counterfactual_gnr_clear"] = capture_json::Parser(row.at("gnr").text == "true" ? "false" : "true").parse();
        const bool late = row.at("outcome").text == "before-final-ocp";
        if (late) input.members["late_ocp_cut"] = capture_json::Parser("true").parse();
        const auto &raw = row.at("raw_words").items;
        auto &trace = input.members["refresh_trace"].items;
        const auto n = uint(row.at("transactions"), 36);
        trace.resize(n);
        std::string observed;
        for (std::size_t i = 0; i < trace.size(); ++i) {
            auto &event = trace[i];
            if (event.has("address") && row.at("probe_status").text != "64") {
                auto &address = event.members["address"];
                if (address.text == "176") address = number(164);
                if (address.text == "180") address = number(168);
            }
            if (event.at("op").text == "read-block") {
                auto &bytes = event.members["bytes"].items;
                const unsigned word = uint(raw[i / 6], 65535);
                bytes[2] = number(word & 255u);
                bytes[3] = number(word >> 8);
                if (!observed.empty()) observed += ',';
                observed += raw[i / 6].text;
            }
        }
        const auto &returned = row.at("returned_mv").items;
        std::string staged;
        for (const auto &mv : returned) {
            if (!staged.empty()) staged += ',';
            staged += mv.text;
        }
        const bool published = row.at("setter_calls").text == "19";
        for (const char *os : {"windows", "linux"}) {
            input.members["original_os"].text = os;
            const auto r = run(boardAction, input);
            assert(r.panel == "w890_mb" && field(r, "original_os").raw == os);
            for (std::size_t i = 0; i < raw.size(); ++i) {
                const auto &v = r.fields[i];
                assert(v.control == labels[i]);
                assert(v.raw == (published ? raw[i].text : ""));
                assert(v.display == (published ? returned[i].text : input.at("prior_labels").at(labels[i]).text));
            }
            assert(field(r, "returned_mv").raw == staged && field(r, "observed_words").raw == observed);
            assert(field(r, "qt_setters").raw == row.at("setter_calls").text);
            assert(field(r, "ec_gate").raw == row.at("gate_at_stop").text);
            assert(field(r, "voltage_transfers").raw == row.at("transactions").text);
            assert(field(r, "later_getters_returned").raw == row.at("later_getters_returned").text);
            assert(field(r, "refresh_outcome").raw == row.at("outcome").text);
            ++boardCases;
        }
    }
}

void oneChangedReply(const Json &base) {
    for (const char *os : {"windows", "linux"}) {
        for (std::size_t changed = 0; changed < 6; ++changed) {
            auto input = base;
            input.members["original_os"].text = os;
            auto &bytes = input.members["refresh_trace"].items[6 * changed + 3].members["bytes"].items;
            bytes = {number(200), number(150), number(0), number(240)};
            const auto r = run(boardAction, input);
            for (std::size_t i = 0; i < 6; ++i) {
                const char *unchanged = i == 0 || i == 1 || i == 3 ? "3050" : "1525";
                assert(r.fields[i].display == (i == changed ? "0" : unchanged));
                assert(r.fields[i].raw == (i == changed ? "61440" : "61696"));
            }
            ++independentInputs;
        }
    }
}

void rail(const Json &base, const Json &evidence) {
    const auto &sites = evidence.at("ordered_setter_sites").items;
    for (const auto &row : evidence.at("matched_cases").items) {
        const auto &variant = row.at("variant");
        const auto &requests = evidence.at("ordered_setters_by_capture").at(variant.text.c_str()).items;
        auto input = base;
        auto &prior = input.members["prior_controls"];
        for (const auto &site : sites) {
            const auto &key = site.at("object").text;
            prior.members[key].kind = Json::String;
            prior.members[key].text = "previous " + key;
        }
        auto &trace = input.members["refresh_trace"].items;
        trace.resize(uint(row.at("observed_events"), 76));
        unsigned gate = 2;
        for (std::size_t i = 0; i < trace.size(); ++i) {
            auto &event = trace[i];
            const auto &op = event.at("op").text;
            if (op == "write-ecram") gate = uint(event.at("value"), 2);
            if (variant.text == "1" && op == "read-word")
                event.members["value"] = number(uint(event.at("value"), 65535) + 1);
            if (variant.text == "1" && op == "read-block") {
                auto &byte = event.members["bytes"].items[2];
                byte = number(uint(byte, 255) ^ (1u + static_cast<unsigned>((i + 1) % 3)));
            }
        }
        const unsigned published = uint(row.at("setter_calls"), 42);
        for (const char *os : {"windows", "linux"}) {
            input.members["original_os"].text = os;
            const auto r = run(railAction, input);
            assert(r.panel == "w890_vrm_module" && field(r, "original_os").raw == os);
            for (std::size_t i = 0; i < sites.size(); ++i) {
                const auto &site = sites[i];
                const auto &key = site.at("object").text;
                if (i < published) {
                    const auto &v = r.fields[i];
                    assert(v.control == key);
                    const bool combo = site.at("method").text == "setCurrentIndex";
                    assert((combo ? v.raw : v.display) == requests[i].items[2].text);
                    ++comparedSetters;
                } else {
                    const auto &v = field(r, key);
                    assert(v.raw == prior.at(key.c_str()).text && v.display == v.raw);
                    ++retainedRailControls;
                }
            }
            assert(field(r, "rail_published").raw == row.at("setter_calls").text);
            assert(field(r, "rail_readers_entered").raw == row.at("original_readers_entered").text);
            assert(field(r, "rail_refresh_transfers").raw == row.at("observed_events").text);
            assert(field(r, "rail_gate_after_refresh").raw == std::to_string(gate));
            assert(field(r, "rail_outcome").raw == (row.at("outcome").text == "returned" ? "refreshed" : "capture-ended"));
            ++railCases;
        }
    }
}

void reject(const char *action, const Json &input) {
    try { run(action, input); }
    catch (const std::invalid_argument &) { ++rejected; return; }
    assert(false);
}

void invalid(const Json &boardInput, const Json &railInput) {
    for (const char *key : {"original_os", "prior_labels", "b4_probe_status", "refresh_trace"}) {
        auto j = boardInput; j.members.erase(key); reject(boardAction, j);
    }
    for (const char *key : {"original_os", "mode_reply_at_80", "refresh_modes", "refresh_trace"}) {
        auto j = railInput; j.members.erase(key); reject(railAction, j);
    }
    auto j = boardInput;
    j.members["extra"] = number(1); reject(boardAction, j);
    j = boardInput; j.members["original_os"].text = "unverified"; reject(boardAction, j);
    j = boardInput; j.members["prior_labels"].members["label_12"] = number(3); reject(boardAction, j);
    j = boardInput; j.members["b4_probe_status"] = number(256); reject(boardAction, j);
    j = boardInput; j.members["b4_probe_status"] = number(225); reject(boardAction, j);
    j = boardInput; j.members["counterfactual_gnr_clear"] = number(1); reject(boardAction, j);
    j = boardInput; j.members["late_ocp_cut"] = number(1); reject(boardAction, j);
    j = boardInput; j.members["late_ocp_cut"] = capture_json::Parser("true").parse();
    j.members["refresh_trace"].items.pop_back(); reject(boardAction, j);
    for (std::size_t i = 0; i < 6; ++i) {
        j = boardInput; j.members["refresh_trace"].items[i].members["op"].text = "other"; reject(boardAction, j);
    }
    j = boardInput; j.members["refresh_trace"].items[7].members["value"] = number(0); reject(boardAction, j);
    j = boardInput; j.members["refresh_trace"].items[8].members["bytes"].items[1] = number(2); reject(boardAction, j);
    j = boardInput; j.members["refresh_trace"].items[10].members["bytes"].items[3] = number(32); reject(boardAction, j);
    j = boardInput; j.members["refresh_trace"].items[11].members["value"] = number(0); reject(boardAction, j);
    j = boardInput; j.members["refresh_trace"].items.push_back(Json{}); reject(boardAction, j);
    j = railInput; j.members["refresh_trace"].items.push_back(Json{}); reject(railAction, j);
    j = railInput; j.members["refresh_modes"].items.pop_back(); reject(railAction, j);
    j = railInput; j.members["prior_controls"].members["other"].kind = Json::String; reject(railAction, j);
    j = railInput; j.members["edits"].kind = Json::Object; reject(railAction, j);
    j = railInput; j.members["refresh_trace"].items[17].members["address"] = number(160); reject(railAction, j);
    for (const bool isBoard : {true, false}) {
        const char *action = isBoard ? boardAction : railAction;
        const unsigned i = isBoard ? 3u : 5u;
        j = isBoard ? boardInput : railInput;
        auto &bytes = j.members["refresh_trace"].items[i].members["bytes"].items;
        bytes[0] = number(256); reject(action, j);
        bytes[0] = number(1); bytes.pop_back(); reject(action, j);
        bytes.push_back(number(0)); bytes.push_back(number(0)); reject(action, j);
    }
}

void publicCaptures() {
    for (const char *sample : {"board-vcore1", "board-prefix", "rail-window"}) {
        const auto text = fixture(sample);
        const auto r = decodeBoardPanelCapture(text);
        assert(!r.error && r.board == "w890" && r.pciVendor == 0x8086 && r.panelTextEdits.empty());
        if (r.action == railAction) {
            assert(field(r, "rail_published").raw == "42" && field(r, "lineEdit_15").display == "5.625");
        } else if (r.action == boardAction && field(r, "voltage_transfers").raw == "36") {
            assert(field(r, "label_8").display == "3050" && field(r, "label_12").raw == "61696");
        } else {
            assert(r.action == boardAction && field(r, "label_9").display == "prior B0 page 1");
            assert(field(r, "returned_mv").raw == "3050" && field(r, "qt_setters").raw == "0");
        }
        ++publicCases;
        const auto edited = simulateBoardPanelEdit(text, {{"lineEdit", "7"}});
        assert(edited.error && edited.fields.empty());
        ++publicCases;
        auto wrongVendor = text;
        wrongVendor.replace(wrongVendor.find("32902"), 5, "4660");
        const auto denied = decodeBoardPanelCapture(wrongVendor);
        assert(denied.error && denied.fields.empty());
        ++publicCases;
        auto wrongGnr = text;
        wrongGnr.replace(wrongGnr.find("true"), 4, "false");
        assert(decodeBoardPanelCapture(wrongGnr).error);
        ++publicCases;
    }
}
}

int main() {
    const auto boardInput = capture_json::Parser(fixture("board-vcore1")).parse().at("inputs");
    const auto railInput = capture_json::Parser(fixture("rail-window")).parse().at("inputs");
    const auto text = readFile("docs/validation/r7-w890-a-rea.json");
    const auto evidence = capture_json::Parser(text, 262144, 32768).parse();
    board(boardInput, evidence.at("board"));
    rail(railInput, evidence.at("rail"));
    oneChangedReply(boardInput);
    invalid(boardInput, railInput);
    publicCaptures();
    std::cout << boardCases << " motherboard and " << railCases << " rail-window original comparisons, "
              << comparedSetters << " ordered rail setters, " << retainedRailControls << " retained rail controls, "
              << independentInputs << " single-reply changes, " << rejected << " malformed captures, "
              << publicCases << " public capture and edit cases\n";
}
