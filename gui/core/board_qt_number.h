// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_qt_integer.h"
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string>

namespace octool { namespace core {

// QString::number(value, 'g', 6) rounds an exact decimal halfway case away
// from zero. General-format streams round it to even. Detect the halfway
// case using the binary significand, without rounding a decimal logarithm.
inline std::string boardQtNumber(double value) {
    if (value == 0) return "0";
    if (std::isnan(value)) return "nan";
    if (std::isinf(value)) return value < 0 ? "-inf" : "inf";

    int exponent;
    const auto fraction = std::frexp(std::fabs(value), &exponent);
    const int digits = std::numeric_limits<double>::digits;
    auto odd = static_cast<std::uint64_t>(std::ldexp(fraction, digits));
    int scale = digits - exponent - 1;
    while (odd % 2 == 0) {
        odd /= 2;
        --scale;
    }
    // A six-digit midpoint is (n + 0.5) times a power of ten, with
    // 100000 <= n <= 999999. Remove the matching power of five to test 2n+1.
    while (scale < 0 && odd % 5 == 0) {
        odd /= 5;
        ++scale;
    }
    while (scale > 0 && odd < 2000000) {
        odd *= 5;
        --scale;
    }
    if (scale == 0 && odd >= 200001 && odd <= 1999999)
        value = std::nextafter(value, std::copysign(std::numeric_limits<double>::infinity(), value));

    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(6) << value;
    return out.str();
}

// Original QString::toDouble(nullptr) used by the captured board controls.
inline double boardQtToDouble(const std::string &text) {
    std::string number;
    for (std::size_t pos = skipBoardQtSpace(text, 0); pos < text.size();) {
        const auto end = skipBoardQtSpace(text, pos);
        if (end != pos) {
            if (end != text.size()) return 0;
            break;
        }
        if (text.compare(pos, 3, "\xe2\x88\x92") == 0) {
            number += '-';
            pos += 3;
        } else {
            const char c = text[pos++];
            number += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        }
    }
    const double infinity = std::numeric_limits<double>::infinity();
    if (number == "inf" || number == "+inf") return infinity;
    if (number == "-inf") return -infinity;
    if (number == "nan") return std::numeric_limits<double>::quiet_NaN();
    if (number.empty() || number.find_first_not_of("0123456789+-.e") != std::string::npos) return 0;
    std::istringstream in(number);
    in.imbue(std::locale::classic());
    double value = 0;
    in >> value;
    if (in.rdbuf()->sgetc() != std::char_traits<char>::eof()) return 0;
    if (in.fail()) return std::abs(value) >= std::numeric_limits<double>::max() ? std::copysign(infinity, value) : 0;
    return value;
}
} }
