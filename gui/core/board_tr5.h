// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_clock_generator.h"
#include <array>

namespace octool { namespace core {
enum class Tr5Board { Unsupported, Wrx90e, Trx50 };

// The original AM5 MB menu tests the host-bridge vendor, then the DMI product.
Tr5Board matchTr5Board(std::uint16_t pciVendor, const std::string &dmi);

using Tr5ClockFixture = ClockGeneratorFixture;
struct Tr5ClockResult : ClockGeneratorResult {
    Tr5Board board = Tr5Board::Unsupported;
};

// On tr5_mb2 the constructor's D2 probe hides only CLK0. Refresh reads both.
Tr5ClockResult refreshTr5Clocks(std::uint16_t pciVendor, const std::string &dmi,
                                const Tr5ClockFixture &fixture, bool respondsAtD2 = true);

struct Tr5EcAccess {
    bool write;
    std::uint8_t reg, bank, value;
};
struct Tr5Selector0Reading {
    std::uint16_t rawVcore = 0, rawOffset = 0;
    std::uint8_t mode = 0;
    unsigned vcoreDisplay = 0, offsetDisplay = 0;
};
Tr5Selector0Reading decodeTr5Selector0(const std::array<std::uint8_t,5> &replies);
struct Tr5Vcore0Result : Tr5Selector0Reading {
    int error = 0;
    Tr5Board board = Tr5Board::Unsupported;
    std::vector<Tr5EcAccess> accesses;
};
// Mock EC bank 4, selector 0. Reply order: registers 7, 8, 5, 9, 10.
Tr5Vcore0Result refreshTr5Vcore0(std::uint16_t pciVendor, const std::string &dmi,
                                const std::vector<std::uint8_t> &replies);
void decodeTr5BoardAction(const std::string &action, const capture_json::Json &inputs,
                          BoardPanelResult &result);
} }
