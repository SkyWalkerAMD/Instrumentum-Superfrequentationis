// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_panel.h"

namespace octool { namespace core {

bool readW790VcoreFivraOcp(const capture_json::Json *observation, bool windows, unsigned channel, unsigned actualPage,
                           unsigned backingWord, unsigned &word, BoardPanelResult &result, bool selectAccepted = true);

std::map<std::string, std::string> decodeW790VcoreFivraOcp(
    const std::string &action, const capture_json::Json &inputs, BoardPanelResult &result,
    const std::map<std::string, std::string> *overrides = nullptr);

} }
