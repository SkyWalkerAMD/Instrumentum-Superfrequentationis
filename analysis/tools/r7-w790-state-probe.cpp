// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "json.h"
#include "r7_w790_a.h"
#include "r7_w790_b.h"
#include "r7_w790_c.h"
#include "r7_w790_d.h"

#include <iostream>

namespace {
using namespace octool::core;
using Edits = std::map<std::string, std::string>;
using Decoder = void (*)(const capture_json::Json &, BoardPanelResult &, const Edits *);

// Three lines per call keep the original JSON numerals intact through the parser.
// Direct mode selects a decoder independently of the board/action under test.
BoardPanelResult run(const std::string &track, const std::string &capture,
                     const std::string &overrides, bool publicRoute) {
    const std::map<std::string, Decoder> decoders{
        {"a", decodeR7W790A}, {"b", decodeR7W790B}, {"c", decodeR7W790C}, {"d", decodeR7W790D}
    };
    BoardPanelResult out;
    try {
        Edits edits;
        if (overrides != "null") {
            const auto data = capture_json::Parser(overrides).parse();
            capture_json::check(data.kind == capture_json::Json::Object, "Expected an edit map");
            for (const auto &item : data.members) {
                capture_json::check(item.second.kind == capture_json::Json::String, "Expected edit text");
                edits.emplace(item.first, item.second.text);
            }
        }
        if (publicRoute) {
            return overrides == "null" ? decodeBoardPanelCapture(capture) : simulateBoardPanelEdit(capture, edits);
        }
        const auto root = capture_json::Parser(capture, BoardPanelCaptureMaxBytes).parse();
        out.board = root.at("board").text;
        out.action = root.at("action").text;
        decoders.at(track)(root.at("inputs"), out, overrides == "null" ? nullptr : &edits);
    } catch (const std::invalid_argument &e) {
        out.error = 1;
        out.detail = e.what();
    }
    return out;
}
}

int main(int argc, char **argv) {
    using namespace octool::cli;
    const bool publicRoute = argc == 2 && std::string(argv[1]) == "--public";
    if (argc != 1 && !publicRoute) return 2;
    std::string track, capture, overrides;
    while (std::getline(std::cin, track)) {
        if (!std::getline(std::cin, capture) || !std::getline(std::cin, overrides)) return 2;
        const auto out = run(track, capture, overrides, publicRoute);
        std::vector<std::string> fields;
        for (const auto &field : out.fields)
            fields.push_back(array({quote(field.control), quote(field.label), quote(field.raw), quote(field.display)}));
        Fields edits;
        for (const auto &edit : out.panelTextEdits) edits.emplace_back(edit.control, quote(edit.value));
        std::cout << object({{"accepted", boolean(out.error == 0)}, {"board", quote(out.board)},
                             {"action", quote(out.action)}, {"panel", quote(out.panel)}, {"detail", quote(out.detail)},
                             {"fields", array(fields)}, {"edits", object(edits)}}) << '\n';
    }
    return std::cin.bad() ? 2 : 0;
}
