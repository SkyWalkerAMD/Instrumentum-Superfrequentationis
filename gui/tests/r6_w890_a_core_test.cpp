// SPDX-License-Identifier: GPL-2.0-only
#include "../core/board_panel.h"
#include "../core/bounded_json.h"
#include "../core/r6_w890_a.h"
#include <algorithm>
#include <cassert>
#include <iostream>

namespace {
using namespace octool::core;
using capture_json::Json;

Json parse(const std::string &text) { return capture_json::Parser(text).parse(); }

Json input() {
    return parse(R"({"b4_probe_status":64,"vout_modes":[248,65],"prior_labels":["old 9","old 18"],
        "devices":[{"address":176,"selected_page":0,"transport":"vector",
        "pages":[[0,0,3,0],[238,15,35,241]]},{"address":172,"selected_page":0,"transport":"vector",
        "pages":[[0,0,2,0],[17,34,1,0]]}]})");
}

Json &chip(Json &in, unsigned index) { return in.members.at("devices").items.at(index); }

BoardPanelResult run(const Json &in) {
    BoardPanelResult result;
    result.action = "board-vcore2-refresh";
    decodeR6W890A(in, result);
    return result;
}

const BoardPanelField *find(const BoardPanelResult &r, const std::string &control) {
    const auto it = std::find_if(r.fields.begin(), r.fields.end(),
        [&](const BoardPanelField &field) { return field.control == control; });
    return it == r.fields.end() ? nullptr : &*it;
}

void expect(const BoardPanelResult &r, const char *control, const std::string &text) {
    const auto *field = find(r, control);
    assert(field && field->display == text);
}

void expectHeld(const BoardPanelResult &r, const std::string &reason, unsigned gate) {
    expect(r, "qt_setters", "0");
    expect(r, "label_9", "old 9");
    expect(r, "label_18", "old 18");
    assert(find(r, "label_9")->raw.empty() && find(r, "label_18")->raw.empty());
    expect(r, "ec_gate", std::to_string(gate));
    expect(r, "outcome", reason);
}

void word(Json &page, unsigned value) {
    page.items.at(2).text = std::to_string(value & 255u);
    page.items.at(3).text = std::to_string(value >> 8);
}

unsigned conversion() {
    unsigned count = 0;
    for (unsigned status = 0; status < 256; ++status) {
        auto in = input();
        const unsigned address = status % 32u == 0 ? 176u : 164u;
        chip(in, 0).members.at("address").text = std::to_string(address);
        in.members.at("b4_probe_status").text = std::to_string(status);
        in.members.at("vout_modes").items[0].text = std::to_string(status);
        const auto r = run(in);
        expect(r, "first_address", std::to_string(address));
        expect(r, "vout_mode_0_format", std::to_string(status / 32u));
        expect(r, "vout_mode_0_exponent", std::to_string(static_cast<int>(status % 32u) - 32));
        expect(r, "label_9", "3400");
        expect(r, "label_18", "250");
        ++count;
    }
    auto in = input();
    for (unsigned code = 0; code < 4096; ++code) {
        const bool gnr = (code & 1u) == 0;
        in.members["counterfactual_gnr_clear"] = parse(gnr ? "false" : "true");
        const unsigned ac = 4095u - code;
        word(chip(in, 0).members.at("pages").items.at(1), code | ((code & 15u) << 12));
        word(chip(in, 1).members.at("pages").items.at(1), ac | ((ac & 15u) << 12));
        const auto r = run(in);
        expect(r, "label_9", std::to_string(code == 0 ? 0u : gnr ? 490u + 10u * code : 245u + 5u * code));
        expect(r, "label_18", std::to_string(ac == 0 ? 0u : 245u + 5u * ac));
        expect(r, "qt_setters", "19");
        ++count;
    }
    return count;
}

unsigned publication() {
    unsigned count = 0;
    for (unsigned rail = 0; rail < 2; ++rail) {
        for (unsigned length = 0; length <= 8; ++length) {
            // The unchanged four-byte capture already exercises both original getters.
            if (rail == 1 && length == 4) continue;
            auto in = input();
            auto &payload = chip(in, rail).members.at("pages").items[1].items;
            payload.resize(length, parse("113"));
            const auto r = run(in);
            if (length < 4) {
                expectHeld(r, "vector-range-error", 0);
                expect(r, "range_index", "3");
                expect(r, "range_length", std::to_string(length));
                assert(!find(r, rail == 0 ? "first_cd_clear" : "ac_cd_clear"));
                assert((find(r, "first_returned") != nullptr) == (rail == 1));
            } else {
                expect(r, "label_9", "3400");
                expect(r, "label_18", "250");
            }
            ++count;
        }
        auto in = input();
        chip(in, rail).members.at("transport") = parse("\"unobserved\"");
        chip(in, rail).members.erase("pages");
        const auto stopped = run(in);
        expectHeld(stopped, "capture-ended-before-vector", 0);
        assert(!find(stopped, "range_index"));
        ++count;
    }
    for (unsigned pages = 0; pages < 4; ++pages) {
        for (unsigned rejected = 0; rejected < 4; ++rejected) {
            auto in = input();
            for (unsigned i = 0; i < 2; ++i) {
                auto &dev = chip(in, i);
                dev.members.at("selected_page").text = std::to_string((pages >> i) & 1u);
                dev.members["select_accepted"] = parse((rejected & (1u << i)) == 0 ? "true" : "false");
            }
            const auto r = run(in);
            expect(r, "label_9", ((rejected & 1u) && !(pages & 1u)) ? "520" : "3400");
            expect(r, "label_18", ((rejected & 2u) && !(pages & 2u)) ? "255" : "250");
            ++count;
        }
    }
    auto in = input();
    in.members["late_ocp_cut"] = parse("true");
    const auto r = run(in);
    expectHeld(r, "capture-ended-before-final-ocp", 2);
    expect(r, "first_returned", "3400");
    expect(r, "ac_returned", "250");
    return count + 1;
}

unsigned registers() {
    auto in = input();
    auto &first = chip(in, 0);
    first.members.at("transport") = parse("\"registers\"");
    unsigned count = 0;
    for (unsigned status = 128; status < 256; ++status) {
        first.members["statuses"] = parse("[" + std::to_string(status) + "]");
        const auto r = run(in);
        expect(r, "label_9", "3400");
        expect(r, "first_launches", "1");
        expect(r, "first_polls", "1");
        expect(r, "first_length_writes", "2");
        expect(r, "first_data_banks", "4 5 6 7");
        ++count;
    }
    for (unsigned busy = 0; busy <= 53; ++busy) {
        auto &statuses = first.members.at("statuses").items;
        statuses.assign(busy, parse("31"));
        statuses.push_back(parse("159"));
        statuses.push_back(parse("255"));
        const auto r = run(in);
        const unsigned polls = busy == 50 ? 52u : std::min(busy + 1u, 52u);
        expect(r, "first_polls", std::to_string(polls));
        expect(r, "first_delays", std::to_string(std::min(busy, 51u)));
        expect(r, "first_launches", busy == 50 ? "2" : "1");
        expect(r, "label_9", "3400");
        ++count;
    }
    auto &repeated = first.members.at("statuses").items;
    repeated.clear();
    for (unsigned i = 0; i < 2; ++i) {
        repeated.insert(repeated.end(), 50, parse("127"));
        repeated.push_back(parse("225"));
    }
    repeated.push_back(parse("192"));
    const auto retried = run(in);
    expect(retried, "first_launches", "3");
    expect(retried, "first_length_writes", "4");
    expect(retried, "first_polls", "103");
    expect(retried, "first_delays", "100");
    expect(retried, "label_9", "3400");
    ++count;
    first.members.at("statuses") = parse("[]");
    for (unsigned i = 0; i <= 51; ++i) {
        const auto r = run(in);
        expectHeld(r, "capture-ended-before-next-status", 0);
        expect(r, "first_polls", std::to_string(i));
        expect(r, "first_data_banks", "");
        first.members.at("statuses").items.push_back(parse("1"));
        ++count;
    }
    first.members.at("statuses") = parse("[159]");
    for (unsigned i = 0; i < 4; ++i) {
        auto cut = in;
        chip(cut, 0).members.at("pages").items[1].items.resize(i);
        const auto r = run(cut);
        expectHeld(r, "capture-ended-before-ec-data-" + std::to_string(4u + i), 0);
        assert(!find(r, "range_index"));
        ++count;
    }
    in.members["counterfactual_word21"] = parse("true");
    for (unsigned value : {0u, 1u, 255u, 256u, 32768u, 65535u}) {
        first.members.at("pages").items[1] = parse("[" + std::to_string(value & 255u) + "," +
                                                   std::to_string(value >> 8) + "]");
        const auto r = run(in);
        expect(r, "label_9", std::to_string((value * 125u) / 32u));
        expect(r, "first_length_writes", "0");
        assert(!find(r, "first_cd_request") && !find(r, "first_cd_clear"));
        ++count;
    }
    return count;
}

unsigned invalid() {
    unsigned count = 0;
    const auto rejected = [&](const Json &in) {
        try { run(in); }
        catch (const std::invalid_argument &) { ++count; return; }
        assert(false);
    };
    for (const char *key : {"devices", "prior_labels", "b4_probe_status", "vout_modes"}) {
        auto in = input(); in.members.erase(key); rejected(in);
    }
    for (const auto &row : std::map<std::string, std::string>{
            {"unknown", "true"}, {"late_ocp_cut", "3"}, {"b4_probe_status", "256"},
            {"prior_labels", "[null,1]"}, {"vout_modes", "[0,256]"}, {"devices", "[]"},
            {"counterfactual_word21", "true"}, {"counterfactual_gnr_clear", "[]"}}) {
        auto in = input(); in.members[row.first] = parse(row.second); rejected(in);
    }
    for (const auto &row : std::map<std::string, std::string>{
            {"unknown", "1"}, {"address", "164"}, {"selected_page", "2"}, {"transport", "\"bad\""},
            {"select_accepted", "1"}, {"statuses", "[]"}, {"pages", "[[256],[]]"}}) {
        auto in = input(); chip(in, 0).members[row.first] = parse(row.second); rejected(in);
    }
    auto in = input(); chip(in, 1).members.at("address").text = "160"; rejected(in);
    in = input(); chip(in, 1).members.at("transport") = parse("\"registers\""); rejected(in);
    chip(in, 1).members["statuses"] = parse("[256]"); rejected(in);
    in = input(); chip(in, 1).members.at("transport") = parse("\"unobserved\""); rejected(in);
    return count;
}
}

int main() {
    const auto values = conversion(), qt = publication(), ec = registers(), bad = invalid();
    std::cout << values << " probe, format and voltage cases; " << qt << " publication and page cases; "
              << ec << " EC register cases; " << bad << " malformed captures; "
              << (values + qt + ec + bad) << " total\n";
}
