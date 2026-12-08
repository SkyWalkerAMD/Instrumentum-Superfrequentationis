// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstddef>
#include <cstdint>

namespace octool { namespace core {
class Tr5FirstApplyBus;
struct BoardPanelResult;
namespace capture_json { struct Json; }

// Capture a single input-buffer observation before one of the six OUTs in
// the banked Enable writer (ELF 0xa7da50, PE 0x4d75e0).
struct Tr5EnableWriteObservation {
    int reg = -1;
    unsigned stage = 0, busyReplies = 0, busyStatus = 0xff;
    int readyStatus = -1;
    bool reached = false;
    std::size_t transferIndex = 0;
    std::uint8_t value = 0;

    void configure(const capture_json::Json &input);
    void appendWire(BoardPanelResult &result) const;
};

// Enable section of tr5_mb2's first Apply slot. The caller owns the simulated
// EC, the following Write / Applied! notice and the panel refresh.
void applyTr5FirstEnable(Tr5FirstApplyBus &bus, bool checked);
} }
