// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// In setter order: Vcore0, VSOC, VDDIO, 1.8VPLL, Vcore1, MC Volt, C1V0,
// TMC, Core0/Soc/Misc/Core1 Offset, VCore0/VCore1 LL.
using Tr5Mb2Readings = std::array<std::int32_t, 14>;
struct Tr5Mb2View {
    std::array<std::string, 14> labels;
    int checked = -1; // No checkbox setter has been observed yet.
};
struct Tr5Mb2Row {
    const char *edit, *caption, *label;
};
Tr5Mb2Row tr5Mb2Row(std::size_t index);
Tr5Mb2View tr5Mb2InitialView();
// Prefix length 0..16: fourteen label setters, the Enable read, then setChecked.
// A partial refresh retains the preceding view in every untouched widget.
void publishTr5Mb2Readings(const Tr5Mb2Readings &readings, std::uint8_t enableByte,
                          std::size_t completedEvents, Tr5Mb2View &view,
                          BoardPanelResult *output = nullptr);

void decodeR7Wrx90C(const capture_json::Json &inputs, BoardPanelResult &result,
                    const std::map<std::string, std::string> *overrides = nullptr);
} }
