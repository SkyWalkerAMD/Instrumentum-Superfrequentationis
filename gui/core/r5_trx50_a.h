// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <string>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// The two TR5 windows call the same generator and scratch helpers.
void checkTr5FallbackRoute(const capture_json::Json &inputs, const BoardPanelResult &result, bool windows);
std::array<std::uint8_t, 8> tr5ManualClockPacket(double clock, bool windows = true);
bool tr5ManualScratch0Enabled(std::uint32_t scratch0);
bool tr5ManualScratch1FromClk1(std::uint32_t scratch0, unsigned strap);
bool tr5ManualScratch1FromClk0(std::uint32_t scratch1, unsigned strap);
std::uint32_t tr5ManualScratchWord(bool scratch0, double clock);
std::uint32_t tr5ProgramInternalClock(double clock, const capture_json::Json &inputs, BoardPanelResult &result);

void decodeTr5ManualClock(const capture_json::Json &inputs, BoardPanelResult &result,
                          const std::map<std::string, std::string> *overrides = nullptr);
} }
