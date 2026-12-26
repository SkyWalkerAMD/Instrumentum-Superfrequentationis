// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_panel.h"

namespace octool { namespace core {
// Choice order in each original row is IOut, temperature, slew up and slew down.
std::string w790VrmChoiceText(std::size_t choice, int index);
void decodeR6W790A(const capture_json::Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides = nullptr);
} }
