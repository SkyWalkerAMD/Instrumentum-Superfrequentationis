// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel.h"

namespace octool { namespace core {

// Replay the three 0x22 edits of the first W790 Apply against the captured EC bytes.
std::map<std::string, std::string> decodeW790RailsApply(const capture_json::Json &inputs, BoardPanelResult &result,
                                                        const std::map<std::string, std::string> *overrides = nullptr);

} }
