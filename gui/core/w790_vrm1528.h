// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_qt_integer.h"

#include <algorithm>
#include <array>

namespace octool { namespace core {

inline const std::array<unsigned, 7> &w790FaonEhvThresholds() {
    static const std::array<unsigned, 7> bounds{{0xc999, 0xc972, 0xc932, 0xc8f5, 0xc8b7, 0xc87a, 0xc83c}};
    return bounds;
}

inline unsigned w790LoadlineLevel(unsigned word, const std::array<unsigned, 7> &bounds) {
    // Each original reader uses unsigned strict JA. Equality advances one level.
    unsigned level = 1;
    for (unsigned bound : bounds) {
        if (word > bound) break;
        ++level;
    }
    return level;
}

inline unsigned w790FaonEhvLoadlineWord(const std::string &text) {
    static const unsigned levels[] = {0xc99a, 0xc973, 0xc933, 0xc8f6, 0xc8b8, 0xc87b, 0xc83d, 0xc800};
    return levels[boardQtLoadlineLevel(text) - 1];
}

// Callers establish that the returned vector reaches index 13.
template <class Block>
void w790PatchFaonF2(Block &block) {
    const std::array<unsigned, 4> patch{{0x60, 0x70, 0x60, 0xaa}};
    std::copy(patch.begin(), patch.end(), block.begin() + 10);
}

} }
