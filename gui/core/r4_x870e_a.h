// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "amd_granite_core_status.h"
#include "r5_x870e_a.h"
#include "r6_x870e_b.h"

namespace octool { namespace core {
constexpr unsigned GraniteHobPmTargetRowCount = 12;

// The MP5 scatter writes 18 rows of eight local core words per target,
// followed by 12 rows of one word per present target, in the same slot order.
constexpr unsigned amdGranitePmTargetWordOffset(unsigned width, unsigned row, unsigned slot) {
    return 0x4b4 + 4 * ((8 * GraniteHobPmRowCount + row) * width + slot);
}

struct AmdGraniteHobPmTargetRow {
    int error = 0;
    const char *detail = "";
    unsigned row = 0;
    unsigned mp5SourceAddress = 0, accumulatorOffset = 0, postAverageMultiplier = 0;
    const char *sourceOperation = "";
    const char *legacyQuirk = "";
    GranitePmPowerTag commonPowerTag;
    GranitePmCommonWords commonServiceWords;
    std::array<AmdGraniteHobPmCell, 2> targets{};
};

// BIOS 2503 / SMU 98.84.0. Source addresses refer to each target's local MP5.
// HOB presence selects the PM storage rank; the imported pair has no boot ID.
AmdGraniteHobPmTargetRow compareAmdGraniteHobPmTargetRow(const AmdGraniteCoreStatus &status,
                                                        const std::vector<std::uint8_t> &pm,
                                                        std::uint32_t version, unsigned row);
} }
