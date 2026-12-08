// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// The original helpers perform five SMBus reads per channel. Each sample is in
// call order: E7, E6, E5, E4, then F0 (FD1) or E0 (FD0).
struct ClockGeneratorFixture {
    std::vector<std::uint8_t> fd1, fd0;
};
struct ClockGeneratorAccess {
    bool write;
    std::uint8_t device, reg, value;
};
struct ClockGeneratorReading {
    std::uint32_t fraction = 0;
    std::uint8_t divisor = 0;
    double value = 0;
    std::string text;
    bool visible = false, complete = false;
};
struct ClockGeneratorResult {
    int error = 0;
    ClockGeneratorReading fd1, fd0;
    std::vector<ClockGeneratorAccess> accesses;
};

ClockGeneratorResult refreshClockGenerator(const ClockGeneratorFixture &fixture, bool fd0Visible = true);
ClockGeneratorFixture parseClockGeneratorFixture(const capture_json::Json &inputs);
bool appendBoardClockChannel(const ClockGeneratorFixture &fixture, bool fd1, bool visible, int pendingReg,
                             BoardPanelResult &result);
void decodeBoardClockGeneratorFields(const capture_json::Json &inputs, BoardPanelResult &result,
                                     bool fd0Visible = true);
} }
