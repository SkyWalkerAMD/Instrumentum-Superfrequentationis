// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "amd_granite_core_status.h"
#include <algorithm>
#include <cerrno>

namespace octool { namespace core {
struct GraniteGuidHob {
    int error;
    std::size_t offset;
    std::size_t length;
};

// Both reference lookups stop at the first matching EFI_HOB_GUID_TYPE.
// Truncated or nonadvancing records cannot be followed in an offline file.
inline GraniteGuidHob findGraniteGuidHob(const std::vector<std::uint8_t> &list,
                                        const std::array<std::uint8_t, 16> &guid) {
    if (list.size() > GraniteHobListMaxBytes) return {-EFBIG, 0, 0};
    std::size_t at = 0;
    while (list.size() - at >= 8) {
        const unsigned type = list[at] | (unsigned(list[at + 1]) << 8);
        const unsigned length = list[at + 2] | (unsigned(list[at + 3]) << 8);
        if (length < 8 || length > list.size() - at) break;
        if (type == 0xffff) return {length == 8 ? -ENOENT : -EINVAL, 0, 0};
        if (type == 4) {
            if (length < 24) break;
            if (std::equal(guid.begin(), guid.end(), list.begin() + at + 8))
                return {0, at, length};
        }
        at += length;
    }
    return {-EINVAL, 0, 0};
}
} }
