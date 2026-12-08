// SPDX-License-Identifier: GPL-2.0-only
// Read complete synthetic board captures and return the actual C++ fields in order.
#include "board_panel.h"
#include "json.h"
#ifndef OCTOOL_R7_PUBLIC_ROUTING
#include "bounded_json.h"
#include "r7_w790_a.h"
#include "r7_w790_b.h"
#include "r7_w790_c.h"
#include "r7_w790_d.h"
#endif
#include <exception>
#include <iostream>

namespace core = octool::core;
namespace cli = octool::cli;

static core::BoardPanelResult evaluate(const std::string &line) {
#ifdef OCTOOL_R7_PUBLIC_ROUTING
    return core::decodeBoardPanelCapture(line);
#else
    const auto capture = core::capture_json::Parser(line, core::BoardPanelCaptureMaxBytes).parse();
    core::BoardPanelResult result;
    result.board = capture.at("board").text;
    result.action = capture.at("action").text;
    const auto &inputs = capture.at("inputs");
    if (result.action == "faon-ehv-voltage-apply" || result.action == "faon-ehv-voltage-refresh")
        core::decodeR7W790A(inputs, result);
    else if (result.action == "vcore-fivra-voltage-apply" || result.action == "vcore-fivra-voltage-refresh")
        core::decodeR7W790B(inputs, result);
    else if (result.action == "vrm-voltage-startup") core::decodeR7W790C(inputs, result);
    else if (result.action == "mb-bclk-apply" || result.action == "mb-bclk-refresh")
        core::decodeR7W790D(inputs, result);
    else throw std::invalid_argument("Unknown W790 edition comparison action");
    return result;
#endif
}

int main() {
    std::string line;
    while (std::getline(std::cin, line)) {
        try {
            const auto result = evaluate(line);
            std::vector<std::string> fields, edits;
            for (const auto &field : result.fields)
                fields.push_back(cli::array({cli::quote(field.control), cli::quote(field.label),
                                             cli::quote(field.raw), cli::quote(field.display)}));
            for (const auto &edit : result.panelTextEdits)
                edits.push_back(cli::array({cli::quote(edit.control), cli::quote(edit.value)}));
            std::cout << cli::object({{"error", std::to_string(result.error)}, {"panel", cli::quote(result.panel)},
                                      {"fields", cli::array(fields)}, {"edits", cli::array(edits)}}) << '\n';
        } catch (const std::exception &failure) {
            std::cout << cli::object({{"error", "1"}, {"detail", cli::quote(failure.what())}}) << '\n';
        }
    }
    return std::cin.eof() ? 0 : 1;
}
