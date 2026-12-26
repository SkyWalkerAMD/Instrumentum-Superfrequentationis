// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "w790_vrm1528.h"
#include <vector>

namespace octool { namespace core {

inline const std::array<unsigned, 7> &w790VcoreFivraThresholds(unsigned channel) {
    static const std::array<std::array<unsigned, 7>, 2> thresholds{{
        {{0xc88b, 0xc86b, 0xc85d, 0xc84c, 0xc83f, 0xc829, 0xc814}},
        {{0xc87f, 0xc858, 0xc849, 0xc83a, 0xc82a, 0xc81b, 0xc80c}}
    }};
    return thresholds.at(channel);
}

inline unsigned w790VcoreFivraLevel(unsigned channel, unsigned word) {
    return w790LoadlineLevel(word, w790VcoreFivraThresholds(channel));
}

inline unsigned w790VcoreFivraLoadlineWord(unsigned channel, const std::string &text) {
    // ELF 0x3c4529/0x3c4769 supply level 1; their seven-entry tables begin
    // at 0x1625dc8/0x1625db8. Levels 1..7 are each one above their strict bounds.
    const unsigned level = boardQtLoadlineLevel(text);
    return level == 8 ? 0xc800u : w790VcoreFivraThresholds(channel)[level - 1] + 1u;
}

// legacy_quirk w790_fivra_loadline_word_writes_page_zero: FIVRA patches its
// F2 on requested page 1, then the separate 0x28 writer explicitly selects 0.
inline void w790PatchVcoreFivraF2(unsigned channel, std::vector<unsigned> &bytes) {
    static const std::array<std::array<unsigned, 4>, 2> patches{{
        {{0x96, 0xbd, 0x5f, 0x77}}, {{0x8c, 0x6e, 0x82, 0x88}}
    }};
    const auto &patch = patches.at(channel);
    for (std::size_t i = 0; i < patch.size(); ++i) bytes.at(10 + i) = patch[i];
}

} }
