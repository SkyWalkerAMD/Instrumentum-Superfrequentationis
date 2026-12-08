// SPDX-License-Identifier: GPL-2.0-only
#include "amd_granite_core_status.h"
#include "amd_granite_mapping.h"
#include "amd_pm.h"
#include <algorithm>
#include <cerrno>

namespace octool { namespace core {
namespace {
constexpr std::array<std::uint8_t, 16> coreStatusGuid{{
    0xda,0xa7,0xdf,0x0c,0x0b,0x0d,0xf0,0x41,0xb9,0x8b,0x0f,0x63,0x59,0xc0,0x85,0x7f
}};
std::uint32_t word(const std::vector<std::uint8_t> &bytes, std::size_t at) {
    return std::uint32_t(bytes[at]) | (std::uint32_t(bytes[at+1]) << 8) |
        (std::uint32_t(bytes[at+2]) << 16) | (std::uint32_t(bytes[at+3]) << 24);
}
}
const char *amdGraniteCoreStateName(unsigned state) {
    switch (state) {
    case 0: return "fuse_disabled";
    case 1: return "runtime_enabled";
    case 2: return "runtime_not_enabled";
    default: return "invalid";
    }
}
const char *amdGraniteCoreDisplayToken(bool present, unsigned state) {
    static const char *const tokens[] = {" x ", " 1 ", " 0 "};
    return present && state < 3 ? tokens[state] : nullptr;
}
AmdGraniteCoreStatus decodeAmdGraniteCoreStatus(const std::vector<std::uint8_t> &bytes) {
    AmdGraniteCoreStatus invalid; invalid.error = -EINVAL;
    if (bytes.size() != 0x210) return invalid;
    // CreateHob rounds the 524-byte request to an 8-byte boundary. The HOB
    // header records 528; bytes 524..527 are unspecified allocator padding.
    // EFI_HOB_GUID_TYPE: type 4, u16 length 0x210, reserved u32 zero.
    if (word(bytes,0) != 0x02100004u || word(bytes,4)) return invalid;
    if (!std::equal(coreStatusGuid.begin(), coreStatusGuid.end(), bytes.begin() + 8)) return invalid;
    const std::size_t payload = 24;
    if (word(bytes,payload) != 2 || word(bytes,payload+4) != 8) return invalid;
    AmdGraniteCoreStatus out;
    out.fuseFlag = word(bytes,payload+8);
    out.presenceMask = word(bytes,payload+12);
    out.inverseControlFlag = word(bytes,payload+0x70);
    if (out.fuseFlag > 1 || out.inverseControlFlag > 1 || out.presenceMask > 3) return invalid;
    // Both flags are assigned only inside a present-target branch. With no
    // target the original producer leaves their zero-initialized words intact.
    if (!out.presenceMask && (out.fuseFlag || out.inverseControlFlag)) return invalid;
    for (unsigned target=0;target<12;++target) {
        const auto disabled = word(bytes,payload+0x10+4*target);
        const auto enabled = word(bytes,payload+0x40+4*target);
        if (target >= out.targets.size()) {
            if (disabled || enabled) return invalid;
            for (unsigned core=0;core<8;++core)
                if (word(bytes,payload+0x74+4*(8*target+core))) return invalid;
            continue;
        }
        if (disabled > 255 || enabled > 255) return invalid;
        auto &record = out.targets[target]; record.index = target;
        record.present = (out.presenceMask & (1u << target)) != 0;
        if (!record.present && (disabled != 255 || enabled)) return invalid;
        record.disabledMask = disabled; record.enabledMask = enabled;
        record.overlapMask = disabled & enabled;
        for (unsigned core=0;core<record.states.size();++core) {
            const auto state = word(bytes,payload+0x74+4*(8*target+core));
            const unsigned expected = disabled & (1u << core) ? 0 : enabled & (1u << core) ? 1 : 2;
            if (state != expected) return invalid;
            record.states[core] = state;
            if (record.present && state != 0) ++record.consumerNonzeroStates;
        }
        out.consumerNonzeroStates += record.consumerNonzeroStates;
    }
    out.valid = true; return out;
}
AmdGraniteCoreStatusLookup locateAmdGraniteCoreStatus(const std::vector<std::uint8_t> &bytes) {
    AmdGraniteCoreStatusLookup result;
    if (bytes.size() > GraniteHobListMaxBytes) {
        result.error = -EFBIG;
        result.detail = "The HOB list exceeds the 1 MiB import limit";
        return result;
    }
    std::size_t at = 0;
    while (bytes.size() - at >= 8) {
        const auto header = word(bytes, at);
        const auto type = header & 0xffff;
        const auto length = header >> 16;
        if (length < 8 || length > bytes.size() - at) break;
        if (type == 0xffff) {
            if (length != 8) break;
            result.error = -ENOENT;
            result.detail = "The HOB list ended before the core-status GUID was found";
            return result;
        }
        if (type == 4) {
            if (length < 24) break;
            if (std::equal(coreStatusGuid.begin(), coreStatusGuid.end(), bytes.begin() + at + 8)) {
                if (length == 528)
                    result.status = decodeAmdGraniteCoreStatus({bytes.begin() + at, bytes.begin() + at + length});
                if (!result.status.valid) {
                    result.error = -EINVAL;
                    result.detail = "The first matching GUID HOB is an invalid core-status record";
                    return result;
                }
                result.recordOffset = at;
                return result;
            }
        }
        at += length;
    }
    result.error = -EINVAL;
    result.detail = "A HOB header or declared record is incomplete or malformed before a match";
    return result;
}
AmdGraniteHobPmRow compareAmdGraniteHobPmRow(const AmdGraniteCoreStatus &status,
                                             const std::vector<std::uint8_t> &pm,
                                             std::uint32_t version, unsigned row) {
    AmdGraniteHobPmRow result;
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
    if (row >= GraniteHobPmRowCount) {
        result.error = -EINVAL;
        result.detail = "The Granite PM core row must be between 0 and 17";
        return result;
    }
    if (pm.size() != amdPmTableSize(version)) {
        result.error = -EMSGSIZE;
        result.detail = "The raw PM file length must match the supplied table version";
        return result;
    }
    result.row = row;
    for (std::size_t target = 0; target < layout.targetSlots.size(); ++target) {
        const int rank = layout.targetSlots[target];
        if (rank < 0) continue;
        for (unsigned core = 0; core < result.targets[target].size(); ++core) {
            auto &cell = result.targets[target][core];
            cell.pmSlot = 8 * rank + int(core);
            cell.byteOffset = amdGranitePmCoreWordOffset(layout.width, row, unsigned(cell.pmSlot));
            cell.raw = word(pm, cell.byteOffset);
        }
    }
    return result;
}
} }
