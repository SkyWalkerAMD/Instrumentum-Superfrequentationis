// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "r4_z790_a.h"
#include "board_panel.h"

namespace octool { namespace core {
namespace adl_self_refresh {
constexpr unsigned Version = 7;
extern const char Format[];
const std::vector<adl_mmio::Field> &fields();
void validate(const capture_json::Json &data, const IntelAdlTimingCapture &capture);
// The original stream left-aligns the label in a 50-column field.
std::string originalLine(const adl_mmio::Field &field, unsigned value);
}
void decodeR7Z790A(const capture_json::Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides = nullptr);
} }
