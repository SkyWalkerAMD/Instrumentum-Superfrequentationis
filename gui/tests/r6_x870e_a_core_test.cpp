// SPDX-License-Identifier: GPL-2.0-only
#include "bounded_json.h"
#include "r6_x870e_a.h"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace octool::core;
namespace {
using capture_json::Json;
unsigned cases = 0;
Json parse(const std::string &text) {
    return capture_json::Parser(text, 1048576, 65536).parse();
}
Json numeric(unsigned n) { return parse(std::to_string(n)); }
Json fixture(const std::string &name) {
    const std::string path = __FILE__;
    std::ifstream file(path.substr(0,path.find_last_of("/\\")+1)
                       + "../../analysis/fixtures/" + name, std::ios::binary);
    assert(file.good());
    const std::string data{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    return parse(data).at("granite_context_model_input");
}
Json run(const Json &input) {
    const auto result = compareGraniteContextModel(input);
    assert(!result.summary.empty());
    const auto out = parse(result.resultJson);
    assert(out.at("same_boot_verified").text == "false" && out.at("mp5_commit_verified").text == "false");
    assert(compareGraniteContextModel(parse(result.inputJson)).resultJson == result.resultJson);
    ++cases;
    return out;
}
void invalid(const Json &input) {
    bool rejected = false;
    try { compareGraniteContextModel(input); }
    catch (const std::invalid_argument &) { rejected = true; }
    assert(rejected);
    ++cases;
}
unsigned uintWord(const Json &x) { return capture_json::uint(x, UINT32_MAX); }

void contexts(Json ref) {
    ref.members.erase("model");
    Json &c = ref.members.at("context");
    for (unsigned save = 0; save < 4; ++save) for (unsigned restore = 0; restore < 4; ++restore) {
        for (unsigned slot = 0x11; slot <= 0x2a; ++slot) {
            c.members["save_mask"] = numeric(save);
            c.members["restore_mask"] = numeric(restore);
            c.members["zero_slots"] = slot == 0x11 ? parse("[]") : parse('[' + std::to_string(slot) + ']');
            const auto out = run(ref).at("context");
            const bool visit = slot == 0x12 || (slot >= 0x13 && (restore & (1u << ((slot-0x13)/12))));
            assert(visit == (out.at("stopped_slot").kind != Json::Null));
            if (visit) assert(uintWord(out.at("stopped_slot")) == slot);
            assert(out.at("broadcasts").items.size() == (visit ? 1u : 2u));
            unsigned restored = 0;
            for (unsigned i = 0; i < 2; ++i) {
                const bool copied = (restore & (1u << i)) && (!visit || slot > 0x1a + 12*i);
                if (copied) ++restored;
                const char *origin = copied ? ((save & (1u << i)) ? "before_save" : "previous_save") : "before_restore";
                assert(uintWord(out.at("target_words").items[i]) == uintWord(c.at(origin).items[i]));
            }
            assert(out.at("restored_targets").items.size() == restored);
        }
    }
    c.members["save_mask"] = numeric(0);
    c.members["restore_mask"] = numeric(3);
    c.members["zero_slots"] = parse("[]");
    c.members["previous_save"] = parse("[null,2143289351]");
    const auto partial = run(ref).at("context");
    assert(partial.at("target_words").items[0].kind == Json::Null);
    assert(uintWord(partial.at("target_words").items[1]) == 2143289351u);
    assert(partial.at("factor_words_if_reinitialized").items[1].kind == Json::Null);
    for (const char *key : {"before_save","previous_save","before_restore","zero_slots","save_mask","restore_mask"}) {
        Json broken = ref;
        broken.members.at("context").members.erase(key);
        invalid(broken);
    }
    c.members["restore_mask"] = numeric(4);
    invalid(ref);
}

void models(Json ref) {
    ref.members.erase("context");
    Json &m = ref.members.at("model");
    const auto base = run(ref).at("model");
    assert(uintWord(base.at("point_count")) == 9);
    const auto &columns = base.at("slot_columns").items;
    assert(columns.size() == 8);
    for (const Json &s : columns) {
        assert(s.items.size() == 5);
        for (const Json &col : s.items) {
            assert(col.items.size() == 17 && col.items[9].kind == Json::Null);
            assert(std::all_of(col.items.begin(),col.items.begin()+9,[](const Json &v){return v.kind==Json::Number;}));
        }
    }
    for (unsigned i = 0; i <= 3; ++i) {
        Json shorter = ref;
        auto &pairs = shorter.members.at("model").members.at("fuse_pairs").items;
        pairs.resize(i);
        if (i == 3) pairs.push_back(parse("[7,9]")); // The observed zero pair terminates the fuse scan.
        const auto out = run(shorter).at("model");
        assert(out.at("common_words").items.size() == 15);
        assert((out.at("point_count").kind == Json::Null) == (i < 3));
        assert((out.at("slot_columns").kind == Json::Null) == (i < 3));
    }
    // A missing RAM word in one slot leaves the other seven derivable.
    for (unsigned i = 0; i < columns.size(); ++i) {
        Json shorter = ref;
        shorter.members.at("model").members.at("slots").items[i].members.at("record_words").items.clear();
        const auto out = run(shorter).at("model").at("slot_columns");
        for (unsigned k = 0; k < columns.size(); ++k) {
            assert((out.items[k].items[0].items[0].kind == Json::Null) == (k == i));
            assert((out.items[k].items[1].items[0].kind == Json::Null) == (k == i));
        }
    }
    for (unsigned i = 0; i < 7; ++i) {
        Json changed = ref;
        changed.members.at("model").members["reciprocal_words"] = parse("[null,null,null,null,null,null,null]");
        changed.members.at("model").members.at("reciprocal_words").items[i] = numeric(0);
        invalid(changed);
    }
    const auto original = m;
    // Supplemental original MP5 model_cases variants 0, 1, 2 and 3.
    // The u32 following {-16, 0, +16} is the first interval's 1/16.
    for (unsigned variant = 0; variant < 4; ++variant) {
        m = original;
        m.members["temperature_codes"] = parse("[240,0,16]");
        const char *selectors[] = {"[0,2]", "[3,1]", "[1,3]", "[3,3]"};
        const unsigned low[]  = {0xc1800000u,0x3d800000u,0u,0x3d800000u};
        const unsigned high[] = {0x41800000u,0u,0x3d800000u,0x3d800000u};
        m.members["temperature_selectors"] = parse(selectors[variant]);
        if (variant == 3) {
            m.members["fuse_pairs"] = parse("[[3,7],[0,29]]");
            // The observed reply of 0x327b0 for its zero denominator is an explicit input.
            m.members["reciprocal_words"] = parse("[null,null,1040187392,null,null,null,null]");
        }
        const auto out = run(ref).at("model");
        const auto &selected = out.at("selected_temperature_words").items;
        assert(uintWord(selected[0]) == low[variant] && uintWord(selected[1]) == high[variant]);
        const auto &q = out.at("legacy_quirk").items;
        assert(q.size() == (variant == 0 ? 0u : variant == 3 ? 2u : 1u));
        if (variant) assert(q.back().text == "x870e_mp5_temperature_selector_three_reads_reciprocal");
        if (variant == 3) assert(q.front().text == "x870e_mp5_short_fuse_prefix_uses_preceding_anchor");
    }
    m = original;
    // A non-dyadic difference requires its returned reciprocal word. The
    // independent active matrix remains known when only that reply is absent.
    m.members.at("frequency_codes").items[1] = numeric(30);
    const auto gap = run(ref).at("model");
    assert(gap.at("slope_words").items[0].kind == Json::Null);
    assert(gap.at("common_words").items[0].kind == Json::Number);
    m.members["reciprocal_words"] = parse("[null,null,null,1051372203,null,null,null]");
    assert(run(ref).at("model").at("slope_words").items[0].kind == Json::Number);
    m = original;
    for (const char *key : {"temperature_codes","temperature_selectors","frequency_codes","margin_codes",
                            "receiver_words","fuse_pairs","slots"}) {
        Json broken = ref;
        broken.members.at("model").members.erase(key);
        invalid(broken);
    }
    m.members.at("slots").items.pop_back();
    invalid(ref);
}
}

int main(int argc, char **argv) {
    if (argc == 2 && std::string(argv[1]) == "--probe") {
        const std::string in{std::istreambuf_iterator<char>(std::cin),std::istreambuf_iterator<char>()};
        std::cout << compareGraniteContextModel(parse(in)).resultJson << '\n';
        return 0;
    }
    const auto main = fixture("r6-x870e-context-model.json");
    const auto both = run(main);
    assert(both.has("context") && both.has("model"));
    contexts(main);
    models(main);
    // This fixture also occurs in the 416-mask matrix above.
    const auto delayed = parse(compareGraniteContextModel(fixture("r6-x870e-context-wait.json")).resultJson).at("context");
    assert(uintWord(delayed.at("stopped_slot")) == 38 && delayed.at("restored_targets").items.size()==1);
    invalid(parse("{}"));
    invalid(parse("{\"context\":null}"));
    invalid(parse("{\"model\":[]}"));
    invalid(parse("{\"same_boot_verified\":1}"));
    std::cout << cases << " X870E firmware model inputs\n";
}
