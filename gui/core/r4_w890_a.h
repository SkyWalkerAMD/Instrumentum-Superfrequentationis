// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_panel.h"
#include <array>

namespace octool { namespace core {

enum class W890VrmAddress : unsigned { Vcore = 0xa0, FaonFivra = 0xa4, Ehv = 0xa8, McVdd = 0xac };

struct W890VrmControls {
    const char *domain;
    unsigned firstCombo, firstEdit, slewWord;
};

using W890VrmFields = std::array<BoardPanelField, 7>;
std::array<W890VrmFields, 2> readW890DualVrmFields(const capture_json::Json &inputs, W890VrmAddress address,
                                                   const W890VrmControls &first, const W890VrmControls &second);
void decodeW890McRefresh(const capture_json::Json &inputs, BoardPanelResult &result);
} }
