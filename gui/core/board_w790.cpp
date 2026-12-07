// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_clock_generator.h"
#include "board_ec.h"

namespace octool { namespace core {

void decodeW790BoardAction(const std::string &action, const capture_json::Json &inputs,
                           BoardPanelResult &result) {
    using capture_json::check;
    result.panel = "w790_mb";
    if (action == "clocks-refresh") {
        decodeBoardClockGeneratorFields(inputs, result);
        return;
    }
    check(action == "rails-refresh", "Unknown W790 board action");
    // w790_mb::refresh, with one byte for each of the three original QLabels.
    const auto raw = boardEcReadBytes(inputs, {{0x22, 1}, {0x22, 2}, {0x22, 3}});
    struct Label {
        const char *control;
        const char *name;
        int base;
    };
    static const Label labels[] = {
        {"label_13", "PCH_V082", 820},
        {"label_14", "PCH_V105", 1050},
        {"label_16", "VNN Main", 1020}
    };
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const auto &label = labels[i];
        result.fields.push_back({label.control, label.name, std::to_string(raw[i]),
                                 std::to_string(boardEcDisplayValue(label.base, raw[i]))});
    }
}

} }
