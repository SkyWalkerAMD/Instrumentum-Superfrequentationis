// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_panel.h"

namespace octool { namespace core {

// Apply returns the text retained by the two QLineEdits after any overrides.
std::map<std::string, std::string> decodeW790OcpAction(
    const std::string &action, const capture_json::Json &inputs, BoardPanelResult &result,
    const std::map<std::string, std::string> *overrides = nullptr);

} }
