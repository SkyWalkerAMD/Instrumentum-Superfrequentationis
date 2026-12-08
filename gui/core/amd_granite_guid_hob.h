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
    // Bounded by the first matching record's declared length and the file.
    // A complete GUID can be visible before the rest of the record arrives.
    std::size_t capturedLength;
};

// Both reference lookups stop at the first matching EFI_HOB_GUID_TYPE.
// Truncated or nonadvancing records cannot be followed in an offline file.
inline GraniteGuidHob findGraniteGuidHob(const std::vector<std::uint8_t> &list,
                                        const std::array<std::uint8_t, 16> &guid) {
    if (list.size() > GraniteHobListMaxBytes) return {-EFBIG, 0, 0, 0};
    std::size_t at = 0;
    while (list.size() - at >= 8) {
        const unsigned type = list[at] | (unsigned(list[at + 1]) << 8);
        const unsigned length = list[at + 2] | (unsigned(list[at + 3]) << 8);
        const auto captured = std::min<std::size_t>(length, list.size() - at);
        if (type == 4 && captured >= 24 && std::equal(guid.begin(), guid.end(), list.begin() + at + 8))
            return {captured == length ? 0 : -EINVAL, at, length, captured};
        if (length < 8 || captured < length || (type == 4 && length < 24)) break;
        if (type == 0xffff) return {length == 8 ? -ENOENT : -EINVAL, 0, 0, 0};
        at += length;
    }
    return {-EINVAL, 0, 0, 0};
}
} }
