// SPDX-License-Identifier: GPL-2.0-only
#include "../core/r4_w890_b.h"
#include "../core/board_panel.h"
#include "../core/bounded_json.h"

#include <array>
#include <cassert>
#include <iostream>

using namespace octool::core;
using capture_json::Json;

namespace {
Json probe() {
    return capture_json::Parser(R"({"transactions":[
        {"op":"write-ecram","register":40,"bank":0,"value":0},
        {"op":"write-ecram","register":2,"bank":0,"value":180},
        {"op":"write-ecram","register":3,"bank":0,"value":0},
        {"op":"write-ecram","register":0,"bank":0,"value":7},
        {"op":"read-ecram","register":1,"bank":0,"value":0}]})").parse();
}

void expectRoute(const Json &input, unsigned status, bool detected) {
    BoardPanelResult result;
    decodeW890AddressProbe(input, result);
    assert(result.panel == "w890_mb" && result.fields.size() == 10);
    const auto &fields = result.fields;
    assert(fields[0].raw == std::to_string(status));
    assert(fields[0].display == (detected ? "Detected" : "Not detected"));
    const std::array<const char *, 4> selectors{{"0x78c", "0x78d", "0x78e", "0x78f"}};
    const std::array<const char *, 4> defaults{{"0xa0", "0xa4", "0xa8", "0xac"}};
    const std::array<const char *, 4> remapped{{"0xa0", "0xb0", "0xb4", "0xac"}};
    for (unsigned i = 0; i < selectors.size(); ++i) {
        assert(fields[i + 1].control == selectors[i] && fields[i + 1].raw == defaults[i]);
        assert(fields[i + 1].display == (detected ? remapped : defaults)[i]);
    }
    const char *const hidden[] = {"label_49", "d1_5", "pushButton_7", "label_48", "d1_6"};
    for (unsigned i = 0; i < 5; ++i)
        assert(fields[5 + i].control == hidden[i] && !fields[5 + i].visible && fields[5 + i].raw == "1");
}

unsigned allStatusBytes() {
    auto input = probe();
    auto &byte = input.members.at("transactions").items.back().members.at("value");
    // Independent expression for the original TEST AL,0x1f; SETE AL.
    for (unsigned status = 0; status < 256; ++status) {
        byte.text = std::to_string(status);
        expectRoute(input, status, status % 32 == 0);
    }
    return 256;
}

unsigned refusedWrites() {
    auto input = probe();
    auto &ops = input.members.at("transactions").items;
    unsigned cases = 0;
    for (unsigned mask = 0; mask < 16; ++mask) {
        for (unsigned i = 0; i < 4; ++i)
            ops[i].members["accepted"] = capture_json::Parser((mask & (1u << i)) ? "false" : "true").parse();
        for (unsigned status : {0xe0u, 1u}) {
            ops.back().members.at("value").text = std::to_string(status);
            expectRoute(input, status, status == 0xe0);
            ++cases;
        }
    }
    return cases;
}

unsigned malformedCaptures() {
    unsigned cases = 0;
    const auto rejects = [&](const Json &input) {
        BoardPanelResult result;
        bool failed = false;
        try { decodeW890AddressProbe(input, result); }
        catch (const std::invalid_argument &) { failed = true; }
        assert(failed && result.fields.empty());
        ++cases;
    };
    const auto base = probe();
    for (unsigned i = 0; i < 5; ++i) {
        auto truncated = base;
        truncated.members.at("transactions").items.resize(i);
        rejects(truncated);
        for (const auto *name : {"register", "bank", "op", "value"}) {
            auto wrong = base;
            auto &field = wrong.members.at("transactions").items.at(i).members.at(name);
            field.text = field.kind == Json::Number ? "256" : "read-word";
            rejects(wrong);
        }
    }
    for (unsigned i = 0; i < 4; ++i) {
        auto reordered = base;
        auto &ops = reordered.members.at("transactions").items;
        std::swap(ops[i], ops[i + 1]);
        rejects(reordered);

        auto wrongOutcome = base;
        wrongOutcome.members.at("transactions").items[i].members["accepted"] = capture_json::Parser("0").parse();
        rejects(wrongOutcome);
    }
    // A missing status differs from a captured 0xff (an ordinary negative probe).
    auto noStatus = base;
    noStatus.members.at("transactions").items.back().members.erase("value");
    rejects(noStatus);
    auto trailing = base;
    trailing.members.at("transactions").items.push_back(Json());
    rejects(trailing);
    auto otherAddress = base;
    otherAddress.members.at("transactions").items[1].members.at("value").text = "176";
    rejects(otherAddress);
    auto swappedArguments = base;
    auto &first = swappedArguments.members.at("transactions").items[0].members;
    std::swap(first.at("register"), first.at("bank"));
    rejects(swappedArguments);
    return cases;
}
}

int main() {
    const auto status = allStatusBytes();
    const auto writes = refusedWrites();
    const auto malformed = malformedCaptures();
    std::cout << "W890 B4 constructor probe: " << status << " status bytes, " << writes
              << " write outcome cases, " << malformed << " malformed captures passed\n";
}
