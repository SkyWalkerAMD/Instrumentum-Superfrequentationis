// SPDX-License-Identifier: GPL-2.0-only
#include "r4_x870e_a.h"
#include "amd_granite_mapping.h"
#include "amd_pm.h"
#include <cerrno>

namespace octool { namespace core {
AmdGraniteHobPmTargetRow compareAmdGraniteHobPmTargetRow(const AmdGraniteCoreStatus &status,
                                                        const std::vector<std::uint8_t> &pm,
                                                        std::uint32_t version, unsigned row) {
    AmdGraniteHobPmTargetRow result;
    if (!status.valid || status.error) {
        result.error = status.error ? status.error : -EINVAL;
        result.detail = "A valid Granite firmware core-status HOB is required";
        return result;
    }
    const auto layout = amdGranitePmSlotLayout(version, status.presenceMask);
    if (layout.error) {
        result.error = layout.error;
        result.detail = layout.detail;
        return result;
    }
    if (row >= GraniteHobPmTargetRowCount) {
        result.error = -EINVAL;
        result.detail = "The Granite firmware target row must be between 0 and 11";
        return result;
    }
    result.commonServiceWords = decodeGranitePmCommonWords(pm);
    if (pm.size() != amdPmTableSize(version)) {
        result.error = -EMSGSIZE;
        result.detail = "The raw PM file length must match the supplied table version";
        return result;
    }

    // MP5 collector 0x2f370..0x2f536, scatter 0x2f54c..0x2f657.
    static constexpr unsigned sourceAddresses[GraniteHobPmTargetRowCount] = {
        0x12804, 0x12848, 0x8030, 0x1280c, 0x12810, 0x1287c,
        0x128a8, 0x12f30, 0x12888, 0x12894, 0x11440, 0x19cfc
    };
    result.row = row;
    result.mp5SourceAddress = sourceAddresses[row];
    result.accumulatorOffset = 4 * (8 * GraniteHobPmRowCount + row);
    result.postAverageMultiplier = row == 11 ? 100u : 1u;
    result.sourceOperation = "binary32";
    if (row == 7) result.sourceOperation = "upper unsigned 16 bits converted to binary32";
    if (row == 8) {
        result.sourceOperation = "binary32 multiplied by binary32[0x1302c], then by 1/65536 during accumulation. "
            "Only a nonzero byte[0x7820] and nonzero elapsed counter update word[0x12884] and source[0x12888]. "
            "Both state blocks use configuration index 0; each target samples its first local block.";
        result.legacyQuirk = GranitePmRow8RetentionQuirk;
    }
    // legacy_quirk: when byte[0x7829] is zero the sensor update retains the
    // previous local word at 0x12810; the collector still includes that word.
    if (row == 4) result.legacyQuirk = "granite_mp5_target_row4_retains_disabled_sensor";
    result.commonPowerTag = decodeGranitePmPowerTag(pm);

    for (std::size_t target = 0; target < layout.targetSlots.size(); ++target) {
        const int slot = layout.targetSlots[target];
        if (slot < 0) continue;
        auto &cell = result.targets[target];
        cell.pmSlot = slot;
        const unsigned at = amdGranitePmTargetWordOffset(layout.width, row, unsigned(slot));
        cell.byteOffset = at;
        cell.raw = std::uint32_t(pm[at]) | (std::uint32_t(pm[at + 1]) << 8) |
                   (std::uint32_t(pm[at + 2]) << 16) | (std::uint32_t(pm[at + 3]) << 24);
    }
    return result;
}
} }
