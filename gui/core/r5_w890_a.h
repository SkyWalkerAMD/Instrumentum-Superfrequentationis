// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <array>
#include <map>
#include <string>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// IOut scale, temperature scale, DVID up and DVID down.
constexpr std::array<int, 4> W890McMaximumIndices{{3, 1, 15, 15}};
// VMin, VMax, load line, IOut scale, temperature scale, DVID up and down.
std::array<std::string, 7> w890McControlNames(unsigned row);
unsigned w890BaseVoltageWord(const std::string &edit, int exponent);
unsigned w890GamerLoadlineWord(const std::string &edit);
std::array<unsigned, 3> w890GamerComboWords(const std::array<int, 4> &indices);
// Validate the captured suffix after the existing VRM reader reports index 3 missing.
void checkW890ShortVrmTrace(const capture_json::Json &refresh);
void decodeR5W890A(const capture_json::Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides = nullptr);
} }
