// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_panel.h"

namespace octool { namespace core {

std::map<std::string, std::string> decodeW790CombinedApply(
    const capture_json::Json &inputs, BoardPanelResult &result,
    const std::map<std::string, std::string> *overrides = nullptr);

void decodeW790SecondApply(const capture_json::Json &inputs, BoardPanelResult &result,
                           const std::map<std::string, std::string> *overrides = nullptr);

} }
