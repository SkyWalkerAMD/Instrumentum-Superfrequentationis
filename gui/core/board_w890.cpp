// SPDX-License-Identifier: GPL-2.0-only
#include "board_ec.h"
#include "board_panel.h"
#include "board_qt_number.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

double capturedDouble(const Json &node) {
    check(node.kind == Json::Number, "Expected a number in gamer_values");
    std::istringstream in(node.text);
    in.imbue(std::locale::classic());
    double value;
    check(static_cast<bool>(in >> value) && std::isfinite(value),
          "gamer_values contains a value outside the finite double range");
    return value;
}

std::int32_t cvttsd2si(double value) {
    // The original issues cvttsd2si r32, m64. An unrepresentable result
    // yields 0x80000000 on this x86 instruction with masked exceptions.
    const double integral = std::trunc(value);
    const auto low = std::numeric_limits<std::int32_t>::min();
    const auto high = std::numeric_limits<std::int32_t>::max();
    return integral >= low && integral <= high ? static_cast<std::int32_t>(integral) : low;
}

struct VrmValues {
    std::array<double, 5> used;
    std::array<std::string, 3> textRaw;
};

VrmValues readGamerValues(const Json &values) {
    check(values.kind == Json::Array, "Expected a gamer_values array");
    const std::size_t count = values.items.size();
    if (count < 5) {
        // The bounds checks at 0xa47a1d..0xa47a4b visit 0, 1, 3, 4.
        const unsigned firstMissing = count < 2 ? static_cast<unsigned>(count) : count < 4 ? 3 : 4;
        throw std::invalid_argument("return_gamer_values is missing index " + std::to_string(firstMissing));
    }

    VrmValues decoded;
    for (std::size_t i = 0; i < count; ++i) {
        const double value = capturedDouble(values.items[i]);
        if (i < decoded.used.size()) decoded.used[i] = value;
        if (i < decoded.textRaw.size()) decoded.textRaw[i] = values.items[i].text;
    }
    return decoded;
}

int controllerExponent(Json node) {
    // The constructor stores (VOUT_MODE & 31) - 32 at vrm192c+0x1d4.
    check(node.kind == Json::Number && node.text.front() == '-', "Expected VRM controller exponent -32..-1");
    node.text.erase(0, 1);
    const auto magnitude = capture_json::uint(node, 32);
    check(magnitude > 0, "Expected VRM controller exponent -32..-1");
    return -static_cast<int>(magnitude);
}

VrmValues readVrmEcTrace(const Json &capture) {
    check(capture.kind == Json::Object && capture.members.size() == 2,
          "Expected controller_exponent and transactions in ec_trace");
    const int exponent = controllerExponent(capture.at("controller_exponent"));
    const auto &transactions = capture.at("transactions");
    check(transactions.kind == Json::Array, "Expected VRM EC transaction array");
    std::size_t next = 0;
    const auto take = [&](const char *op, unsigned command, std::size_t members) -> const Json & {
        check(next < transactions.items.size(), "Missing VRM EC transaction");
        const auto &transaction = transactions.items[next++];
        check(transaction.kind == Json::Object && transaction.members.size() == members &&
              capture_json::equals(transaction.at("op"), Json::String, op) &&
              capture_json::uint(transaction.at("address"), 255) == 0xa0 &&
              capture_json::uint(transaction.at("command"), 255) == command,
              "VRM EC operation, address or command disagrees with the VCore read sequence");
        return transaction;
    };
    const auto block = [&](const char *op) -> const Json & {
        const auto &transaction = take(op, 0xcd, 5);
        check(capture_json::uint(transaction.at("length"), 255) == 4, "VRM EC block request length must be four");
        const auto &bytes = transaction.at("bytes");
        check(bytes.kind == Json::Array, "Expected VRM EC block bytes");
        return bytes;
    };
    const auto writeSelector = [&](unsigned value) {
        const auto &bytes = block("write-block").items;
        check(bytes.size() == 4, "VRM EC selector must contain four bytes");
        for (std::size_t i = 0; i < bytes.size(); ++i)
            check(capture_json::uint(bytes[i], 255) == (i == 1 ? value : 0), "Wrong VRM EC selector");
    };

    check(capture_json::uint(take("write-byte", 0, 4).at("value"), 255) == 0, "Expected VRM page zero");
    const auto minimum = capture_json::uint(take("read-word", 0x2b, 4).at("value"), 65535);
    const auto maximum = capture_json::uint(take("read-word", 0x24, 4).at("value"), 65535);
    static const unsigned selectors[] = {7, 1, 2, 5};
    std::array<unsigned, 4> words;
    for (std::size_t i = 0; i < words.size(); ++i) {
        writeSelector(selectors[i]);
        const auto &bytes = block("read-block").items;
        check(bytes.size() >= 4, "VRM EC read-block is missing index 3");
        for (const auto &byte : bytes) capture_json::uint(byte, 255);
        words[i] = capture_json::uint(bytes[2], 255) | (capture_json::uint(bytes[3], 255) << 8);
    }
    writeSelector(0);
    check(next == transactions.items.size(), "Unexpected trailing VRM EC transaction");

    // 0x3d1a97..0x3d1abe rounds the power, word product and x1000 to
    // binary32 before storing a double. The LL calculation uses binary64.
    const float scale = std::ldexp(1.0f, exponent);
    VrmValues values;
    values.used = {{(static_cast<float>(minimum) * scale) * 1000.0f,
                    (static_cast<float>(maximum) * scale) * 1000.0f,
                    std::min(19.98, words[0] * 5.0 / 256.0),
                    static_cast<double>(words[1]), static_cast<double>(words[2])}};
    values.textRaw = {{std::to_string(minimum), std::to_string(maximum), std::to_string(words[0])}};
    return values;
}

void refreshVrm(const Json &inputs, BoardPanelResult &result) {
    const bool hasTrace = inputs.has("ec_trace");
    const auto decoded = hasTrace ? readVrmEcTrace(inputs.at("ec_trace")) : readGamerValues(inputs.at("gamer_values"));
    const auto &used = decoded.used;
    const auto iout = cvttsd2si(used[3]);
    const auto temp = cvttsd2si(used[4]);
    // Both slew controls use the temperature index in the original,
    // including when the backend supplies another word after it.
    const auto bits = static_cast<std::uint32_t>(temp);
    const unsigned up = bits & 15u;
    const unsigned down = (bits >> 4) & 15u;
    static const char *const ioutItems[] = {"100%", "75%", "50%", "25%"};
    static const char *const tempItems[] = {"100%", "50%"};
    result.fields = {
        {"comboBox", "IOut Scale", std::to_string(iout), iout >= 0 && iout < 4 ? ioutItems[iout] : ""},
        {"comboBox_2", "Temp Scale", std::to_string(temp), temp >= 0 && temp < 2 ? tempItems[temp] : ""},
        {"comboBox_3", "DVID Slew Up", std::to_string(up), boardQtNumber((up + 1) * 2.5) + "mV/uS"},
        {"comboBox_4", "DVID Slew Down", std::to_string(down),
            down ? boardQtNumber(down * 0.25) + " of Up" : "Same as Up"},
        {"lineEdit", "VMin", decoded.textRaw[0], std::to_string(cvttsd2si(used[0]))},
        {"lineEdit_2", "VMax", decoded.textRaw[1], std::to_string(cvttsd2si(used[1]))},
        {"lineEdit_3", "Gamer LL Override MOhms", decoded.textRaw[2], boardQtNumber(used[2])}
    };
    result.detail = "VCore_1.8V_In (selector 0x78c). Raw combo values are requested indices.";
    if (hasTrace) result.detail += " Raw text-field values are the simulated EC words.";
}

void refreshRails(const Json &inputs, BoardPanelResult &result) {
    const auto bytes = boardEcReadBytes(inputs, {{0x22, 1}, {0x22, 2}, {0x20, 3}, {0x20, 2}, {0x20, 1}});
    // Qt updates PCH_V082 first even though PCH_V105 was read first.
    struct Rail { const char *control; const char *label; std::size_t index; int base; };
    static const Rail rails[] = {
        {"label_13", "PCH_V082", 1, 820}, {"label_14", "PCH_V105", 0, 1050},
        {"label_16", "VNN Main", 2, 1020}, {"label_20", "CPU 3.3V", 3, 3300},
        {"label_22", "PCH_V18A", 4, 1800}
    };
    for (const auto &rail : rails) {
        const auto raw = bytes[rail.index];
        result.fields.push_back({rail.control, rail.label, std::to_string(raw),
                                 std::to_string(boardEcDisplayValue(rail.base, raw))});
    }
    result.detail = "EC byte replies in W890 read order, with the five original decimal label values.";
}
}

void decodeW890BoardAction(const std::string &action, const capture_json::Json &inputs,
                           BoardPanelResult &result) {
    check(inputs.kind == Json::Object && inputs.members.size() == 1, "Expected one W890 capture input");
    if (action == "vrm-refresh") {
        result.panel = "w890_vrm_module";
        refreshVrm(inputs, result);
    } else if (action == "rails-refresh") {
        result.panel = "w890_mb";
        refreshRails(inputs, result);
    } else {
        throw std::invalid_argument("Unsupported W890 panel action");
    }
}
} }
