// SPDX-License-Identifier: GPL-2.0-only
#pragma once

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
} }
