// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstdint>
#include <string>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// Windows tr5_mb2, missing D2. Each returned MMIO call has its own status
// and optional output word. A missing call ends the captured prefix.
void validateTr5FchApply(const capture_json::Json &inputs);
bool publishTr5FchClock(const capture_json::Json &replies, BoardPanelResult &result,
                       std::string &clk1Text, const std::uint32_t *register10 = nullptr);
void decodeTr5FchClockRefresh(const capture_json::Json &inputs, BoardPanelResult &result);
} }
