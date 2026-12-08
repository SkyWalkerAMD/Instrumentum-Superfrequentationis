// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel.h"

namespace octool { namespace core {

void decodeR7W790Platform(const capture_json::Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *overrides = nullptr);

} }
