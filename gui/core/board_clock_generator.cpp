// SPDX-License-Identifier: GPL-2.0-only
#include "board_clock_generator.h"
#include "board_panel.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include <cerrno>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
ClockGeneratorReading readClock(const std::vector<std::uint8_t> &replies, std::uint8_t divisorReg,
                                bool visible, std::vector<ClockGeneratorAccess> &accesses) {
    ClockGeneratorReading reading;
    reading.visible = visible;
    accesses.push_back({true, 0xd2, 0xfd, 1});
    for (unsigned i = 0; i < 4; ++i) {
        const auto reg = static_cast<std::uint8_t>(0xe7 - i);
        accesses.push_back({false, 0xd2, reg, replies[i]});
        reading.fraction = (reading.fraction << 8) | replies[i];
    }
    reading.divisor = replies[4];
    accesses.push_back({false, 0xd2, divisorReg, reading.divisor});
    const long double denominator = std::ldexp(static_cast<long double>(reading.fraction), -28) + reading.divisor;
    // The x87 helpers spill to a double, then the panels call QString::number(value, 'g', 6).
    reading.value = denominator == 0 ? std::numeric_limits<double>::infinity()
                                     : static_cast<double>(10000.0L / denominator);
    reading.text = boardQtNumber(reading.value);
    return reading;
}

std::vector<std::uint8_t> readReplies(const capture_json::Json &array) {
    capture_json::check(array.kind == capture_json::Json::Array && array.items.size() == 5,
                        "Each clock channel requires five mock SMBus reply bytes");
    std::vector<std::uint8_t> replies;
    for (const auto &byte : array.items)
        replies.push_back(static_cast<std::uint8_t>(capture_json::uint(byte, 255)));
    return replies;
}

BoardPanelField clockField(const ClockGeneratorReading &reading, const char *control,
                           const char *label, const char *divisorReg) {
    std::ostringstream raw;
    raw.imbue(std::locale::classic());
    raw << "E7..E4=0x" << std::hex << std::setfill('0') << std::setw(8) << reading.fraction
        << ' ' << divisorReg << "=0x" << std::setw(2) << unsigned(reading.divisor);
    return {control, label, raw.str(), reading.text, reading.visible};
}
}

ClockGeneratorResult refreshClockGenerator(const ClockGeneratorFixture &fixture, bool fd0Visible) {
    ClockGeneratorResult result;
    if (fixture.fd1.size() != 5 || fixture.fd0.size() != 5) {
        result.error = -EINVAL;
        return result;
    }
    result.fd1 = readClock(fixture.fd1, 0xf0, true, result.accesses);
    result.fd0 = readClock(fixture.fd0, 0xe0, fd0Visible, result.accesses);
    return result;
}

void decodeBoardClockGeneratorFields(const capture_json::Json &inputs, BoardPanelResult &result,
                                     bool fd0Visible) {
    const ClockGeneratorFixture fixture{readReplies(inputs.at("fd1")), readReplies(inputs.at("fd0"))};
    const auto clocks = refreshClockGenerator(fixture, fd0Visible);
    result.fields.push_back(clockField(clocks.fd1, "d1_5", "CLK1", "F0"));
    result.fields.push_back(clockField(clocks.fd0, "d1_6", "CLK0", "E0"));
}
} }
