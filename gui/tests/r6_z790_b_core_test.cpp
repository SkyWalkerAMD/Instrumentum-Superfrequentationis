// SPDX-License-Identifier: GPL-2.0-only
#include "r6_z790_b.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <cassert>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <sstream>

using namespace octool::core;
using capture_json::Json;
namespace {
unsigned valid = 0, rejected = 0;

Json json(const std::string &s) { return capture_json::Parser(s).parse(); }
const BoardPanelField *find(const BoardPanelResult &r, const std::string &key) {
    for (const auto &field : r.fields) if (field.control == key) return &field;
    return nullptr;
}
const BoardPanelField &get(const BoardPanelResult &r, const char *key) {
    const auto *field = find(r, key);
    assert(field);
    return *field;
}
std::string hex(std::uint64_t word) {
    std::ostringstream out;
    out << "0x" << std::hex << std::setw(16) << std::setfill('0') << word;
    return out.str();
}
Json word(std::uint64_t value) { return json("\"" + hex(value) + "\""); }
Json input(bool writing) {
    return json(writing ? R"({"pci_device":42752,"hedt_bdf":-1,"option":5,"value_text":"1","core_text":"","core_count":1,"groups":[42],"targets":[4294967295],"reads":[],"set_accepts":[]})"
                        : R"({"pci_device":42752,"hedt_bdf":-1,"view":"panel","ordinal":0,"groups":[42],"targets":[4294967295],"reads":[]})");
}
using Edits = std::map<std::string, std::string>;
BoardPanelResult decode(const Json &in, const std::string &action, const Edits *edits = nullptr) {
    BoardPanelResult r;
    r.action = action;
    r.board = "z790";
    r.pciVendor = 0x8086;
    decodeR6Z790B(in, r, edits);
    return r;
}
void ratioWrites() {
    for (unsigned row : {5u, 6u}) for (unsigned bit = 0; bit < 32; ++bit)
        for (unsigned val : {0u, 255u, 256u, 257u}) {
            const std::uint32_t mask = UINT32_C(1) << bit;
            auto in = input(true);
            in.members["option"] = json(std::to_string(row));
            in.members["value_text"] = json("\"" + std::to_string(val) + "\"");
            in.members["core_text"] = json("\"-1\"");
            const std::uint32_t inverted = mask ^ UINT32_MAX;
            const auto ready = word(mask), other = word(inverted);
            in.members["reads"].items = row == 5 ? std::vector<Json>{other, ready, word(0), word(0), other, ready}
                                                 : std::vector<Json>{ready, other};
            in.members["set_accepts"] = json("[false,false]");
            const auto r = decode(in, "ocmb-ratio-write");
            const auto final = (inverted & UINT32_C(0xffffff00)) | (val & 255u);
            assert(get(r, "lineEdit_75").visible == (row == 5));
            assert(get(r, "label_68").visible == (row == 5));
            assert(r.panelTextEdits.front().minimumIndex == 5 && r.panelTextEdits.front().maximumIndex == 6);
            assert(get(r, "target_0").display == "/dev/cpu/-1/msr");
            if (row == 5) {
                assert(get(r, "set_0").raw == hex(UINT64_C(0x8000001500000000) | (mask | 8u)));
                assert(get(r, "set_1").raw == hex(UINT64_C(0x8000001100000000) | final));
                assert(get(r, "selected_core").raw == "0" && !find(r, "notice"));
            } else {
                assert(get(r, "set_0").raw == hex(UINT64_C(0x8000001d00000000) | final));
                assert(!find(r, "selected_core") && get(r, "notice").display == "Applied!");
            }
            ++valid;
        }
}

void shortTransfers() {
    constexpr auto payload = UINT64_C(0x8201020304050671);
    constexpr auto stack = UINT64_C(0x71f1f2f3f4f5f6e7);
    for (int len = -1; len <= 8; ++len) for (const bool seeded : {false, true})
        for (const bool perCore : {false, true}) {
            auto in = input(false);
            if (!perCore) {
                in.members["view"] = json("\"global-refresh\"");
                in.members["reads"].items.push_back(word(0));
            }
            const auto sample = json(R"({"transfer_result":)" + std::to_string(len) +
                R"(,"transfer_word":")" + hex(payload) + R"(","stack_seed":)" +
                (seeded ? "\"" + hex(stack) + "\"" : "null") + "}");
            in.members["reads"].items.push_back(sample);
            const auto r = decode(in, "ocmb-ratio-read");
            const auto n = static_cast<unsigned>(len < 0 ? 0 : len);
            const auto mask = n == 8 ? UINT64_MAX : (UINT64_C(1) << (8 * n)) - 1;
            const auto value = (payload & mask) | (seeded ? stack & ~mask : 0);
            auto raw = hex(value);
            if (!seeded) for (unsigned j = 0; j < (8 - n) * 2; ++j) raw[2 + j] = '?';
            assert(get(r, perCore ? "read_0" : "read_1").raw == raw);
            if (perCore && !seeded && n < 8) {
                assert(get(r, "boundary").raw == "unconfirmed_busy" && !find(r, "ratio"));
            } else if (perCore && (value & (UINT64_C(1) << 63))) {
                assert(get(r, "boundary").raw == "capture_end");
            } else if (!seeded && !n) assert(get(r, "boundary").raw == "unconfirmed_payload");
            else assert(get(r, perCore ? "ratio" : "global_sample").raw == std::to_string(value & 255u));
            ++valid;
        }
}

void boundaries() {
    for (std::uint32_t ordinal : {0u, 1u, 2u, UINT32_C(0x80000000), UINT32_MAX}) {
        auto in = input(true);
        in.members["core_text"] = json("\"" + std::to_string(ordinal) + "\"");
        in.members["reads"].items = {word(1), word(8), word(0)};
        in.members["targets"] = json("[]");
        const auto r = decode(in, "ocmb-ratio-write");
        assert(get(r, "set_0").raw == hex(UINT64_C(0x8000001500000008)) && !find(r, "set_1"));
        assert(get(r, "boundary").raw == "std::out_of_range");
        assert(get(r, "boundary").display == (ordinal == 0 ? "target" : "group"));
        assert(get(r, "boundary_index").raw == std::to_string(ordinal));
        if (ordinal == UINT32_MAX) assert(get(r, "boundary_index").display == "0xffffffffffffffff");
        ++valid;
    }
    for (unsigned polls : {0u, 1u, 50u, 100u, 101u, 102u, 500u}) {
        auto in = input(true);
        in.members["option"] = json("6");
        in.members["reads"].items.assign(polls, json("null"));
        const auto r = decode(in, "ocmb-ratio-write");
        assert(get(r, "boundary").display == "bulk_first_ready" && !find(r, "notice"));
        assert(!find(r, "get_1") && !find(r, "set_0"));
        ++valid;
    }
    auto in = input(true);
    in.members["core_count"] = json("0");
    const Edits switchRow{{"domain_2","6"},{"lineEdit_75","invalid hidden input"}};
    const auto r = decode(in, "ocmb-ratio-write", &switchRow);
    assert(get(r, "notice").display == "Applied!" && !get(r, "lineEdit_75").visible && !find(r, "get_0"));
    ++valid;
    const Edits empty{{"lineEdit_2",""}};
    const auto warning = decode(in, "ocmb-ratio-write", &empty);
    assert(get(warning, "notice").display == "Nothing to Write!" && get(warning, "lineEdit_75").visible);
    ++valid;
    for (const auto &adjust : {"25.0","-50.0","0.0","null"}) {
        auto query = input(false);
        query.members["view"] = json("\"report\"");
        query.members["reads"].items = {word(42)};
        query.members["granular_minus"] = json(adjust);
        const auto out = decode(query, "ocmb-ratio-read");
        if (std::string(adjust) == "null") assert(get(out, "boundary").display == "get_granular_frequency_minus");
        else assert(get(out, "ratio").display == (std::string(adjust)=="25.0"?"41.75":std::string(adjust)=="-50.0"?"42.5":"42"));
        ++valid;
    }
}

void bad(const Json &in, const std::string &action, const Edits *edit = nullptr) {
    try { decode(in, action, edit); }
    catch (const std::invalid_argument &) { ++rejected; return; }
    assert(false);
}
void invalidInputs() {
    for (const auto &entry : std::map<std::string, std::string>{{"option","4"},{"value_text","5"},{"core_text","null"},
           {"core_count","-1"},{"groups","{}"},{"groups","[65536]"},{"targets","[4294967296]"},
           {"reads","false"},{"pci_device","42753"},{"hedt_bdf","0"},{"set_accepts","[3]"},{"wrapper_ok","0"}}) {
        auto in = input(true); in.members[entry.first] = json(entry.second); bad(in,"ocmb-ratio-write");
    }
    for (const auto &entry : {R"({"transfer_result":9,"transfer_word":"0x0000000000000000"})",
                              R"({"transfer_result":-2,"transfer_word":"0x0000000000000000"})",
                              R"({"transfer_result":8,"transfer_word":5})",R"("0xff")"}) {
        auto in = input(false); in.members["reads"].items = {json(entry)}; bad(in,"ocmb-ratio-read");
    }
    const Edits unknown{{"lineEdit_3","3"}}, option{{"domain_2","17"}};
    bad(input(true),"ocmb-ratio-write",&unknown);
    bad(input(true),"ocmb-ratio-write",&option);
    bad(input(false),"ocmb-ratio-read",&unknown);
    bad(input(false),"unknown");
}

void probe() {
    // A test-only stream adapter for independent original-instruction differential checks.
    std::string line;
    while (std::getline(std::cin, line)) {
        const auto obj = json(line);
        const auto r = decode(obj.at("inputs"), obj.at("action").text);
        for (const auto &f : r.fields)
            std::cout << f.control << '\t' << f.label << '\t' << f.raw << '\t' << f.display << '\t' << f.visible << '\n';
        std::cout << "END\n";
    }
}
}

int main(int argc, char **argv) {
    if (argc == 2 && std::string(argv[1]) == "--domains") {
        for (const auto *item : z790OcmbDomains()) std::cout << item << '\n';
        return 0;
    }
    if (argc == 2 && std::string(argv[1]) == "--probe") { probe(); return 0; }
    assert(argc == 1);
    ratioWrites(); shortTransfers(); boundaries(); invalidInputs();
    std::cout << valid << " independent simulated inputs and " << rejected << " expected rejections\n";
    return 0;
}
