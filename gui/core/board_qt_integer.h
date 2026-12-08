// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstddef>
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
