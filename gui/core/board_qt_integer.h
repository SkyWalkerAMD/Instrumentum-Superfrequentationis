// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <cstring>
#include <string>

namespace octool { namespace core {
inline std::size_t skipBoardQtSpace(const std::string &text, std::size_t pos) {
    // QString::toUInt uses the C locale, with QChar whitespace at the edges.
    // Match the UTF-8 bytes here so CLI and GUI imports have the same result.
    static const char *const multibyte[] = {
        "\xc2\x85", "\xc2\xa0", "\xe1\x9a\x80", "\xe2\x80\x80", "\xe2\x80\x81",
        "\xe2\x80\x82", "\xe2\x80\x83", "\xe2\x80\x84", "\xe2\x80\x85", "\xe2\x80\x86",
        "\xe2\x80\x87", "\xe2\x80\x88", "\xe2\x80\x89", "\xe2\x80\x8a", "\xe2\x80\xa8",
        "\xe2\x80\xa9", "\xe2\x80\xaf", "\xe2\x81\x9f", "\xe3\x80\x80"
    };
    while (pos < text.size()) {
        const auto ch = static_cast<unsigned char>(text[pos]);
        if (ch == ' ' || (ch >= '\t' && ch <= '\r')) { ++pos; continue; }
        if (ch < 0x80) break;
        const auto start = pos;
        for (const char *space : multibyte) {
            const auto length = std::strlen(space);
            if (text.compare(pos, length, space) == 0) { pos += length; break; }
        }
        if (pos == start) break;
    }
    return pos;
}
// Original QString::toUInt/toInt base 10, ok=nullptr. An invalid nonempty
// string still enters its QLineEdit branch and converts to zero.
inline std::int64_t boardQtEditNumber(const std::string &text, bool signedInput) {
    std::size_t pos = skipBoardQtSpace(text, 0);
    bool negative = false;
    if (pos < text.size() && text[pos] == '+') ++pos;
    else if (pos < text.size() && text[pos] == '-') { negative = true; ++pos; }
    else if (text.compare(pos, 3, "\xe2\x88\x92") == 0) { negative = true; pos += 3; }
    if (negative && !signedInput) return 0;
    const std::uint64_t limit = signedInput ? (negative ? UINT64_C(2147483648) : UINT64_C(2147483647))
                                           : std::numeric_limits<std::uint32_t>::max();
    const auto firstDigit = pos;
    std::uint64_t value = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
        value = value * 10 + static_cast<unsigned>(text[pos++] - '0');
        if (value > limit) return 0;
    }
    if (pos == firstDigit || skipBoardQtSpace(text, pos) != text.size()) return 0;
    return negative ? -static_cast<std::int64_t>(value) : static_cast<std::int64_t>(value);
}

inline unsigned boardQtLoadlineLevel(const std::string &text) {
    // The two original switches use level one for conversion failure or values outside 2..8.
    std::size_t pos = skipBoardQtSpace(text, 0);
    if (pos < text.size() && text[pos] == '+') ++pos;
    while (pos < text.size() && text[pos] == '0') ++pos;
    if (pos == text.size() || text[pos] < '2' || text[pos] > '8') return 1;
    const unsigned level = static_cast<unsigned>(text[pos++] - '0');
    return skipBoardQtSpace(text, pos) == text.size() ? level : 1;
}
} }
