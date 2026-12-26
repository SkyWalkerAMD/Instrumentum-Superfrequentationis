// SPDX-License-Identifier: GPL-2.0-only
#include "board_ec.h"
#include "board_panel.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include "r4_w890_a.h"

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
    std::array<double, 6> used{};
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
    // Both controller constructors store (VOUT_MODE & 31) - 32 per page.
    check(node.kind == Json::Number && node.text.front() == '-', "Expected VRM controller exponent -32..-1");
    node.text.erase(0, 1);
    const auto magnitude = capture_json::uint(node, 32);
    check(magnitude > 0, "Expected VRM controller exponent -32..-1");
    return -static_cast<int>(magnitude);
}

std::array<VrmValues, 2> readVrmEcTrace(const Json &capture, W890VrmAddress address) {
    check(capture.kind == Json::Object && capture.members.size() == 2,
          "Expected controller exponent input and transactions in ec_trace");
    const bool dual = address == W890VrmAddress::FaonFivra || address == W890VrmAddress::McVdd;
    const bool includesEcGates = address != W890VrmAddress::Vcore;
    std::array<int, 2> exponents{};
    if (dual) {
        const auto &list = capture.at("controller_exponents");
        check(list.kind == Json::Array && list.items.size() == 2, "Expected an exponent for each VRM page");
        exponents = {{controllerExponent(list.items[0]), controllerExponent(list.items[1])}};
    } else {
        exponents[0] = controllerExponent(capture.at("controller_exponent"));
    }
    const auto &transactions = capture.at("transactions");
    check(transactions.kind == Json::Array, "Expected VRM EC transaction array");
    std::size_t next = 0;
    const auto take = [&](const char *op, unsigned command, std::size_t members) -> const Json & {
        check(next < transactions.items.size(), "Missing VRM EC transaction");
        const auto &transaction = transactions.items[next++];
        check(transaction.kind == Json::Object && transaction.members.size() == members &&
              capture_json::equals(transaction.at("op"), Json::String, op) &&
              capture_json::uint(transaction.at("address"), 255) == static_cast<unsigned>(address) &&
              capture_json::uint(transaction.at("command"), 255) == command,
              "VRM EC operation, address or command disagrees with the selected VRM read sequence");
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

    const auto ecRam = [&](unsigned value) {
        check(next < transactions.items.size(), "Missing VRM EC RAM gate");
        const auto &t = transactions.items[next++];
        // Older captures named the helper's register argument "bank" and its bank argument "index".
        check(t.kind == Json::Object && t.members.size() == 4 &&
              capture_json::equals(t.at("op"), Json::String, "write-ecram") &&
              capture_json::uint(t.at("bank"), 255) == 0 && capture_json::uint(t.at("index"), 255) == 4 &&
              capture_json::uint(t.at("value"), 255) == value,
              "Expected VRM EC RAM gate at bank 4, register 0 (capture keys bank=0, index=4)");
    };

    std::array<VrmValues, 2> rows;
    if (includesEcGates) ecRam(0);
    for (unsigned page = 0; page < (dual ? 2u : 1u); ++page) {
        check(capture_json::uint(take("write-byte", 0, 4).at("value"), 255) == page, "Unexpected VRM page");
        const auto minimum = capture_json::uint(take("read-word", 0x2b, 4).at("value"), 65535);
        const auto maximum = capture_json::uint(take("read-word", 0x24, 4).at("value"), 65535);
        static const unsigned selectors[] = {7, 1, 2, 5};
        std::array<unsigned, 4> words;
        for (std::size_t i = 0; i < words.size(); ++i) {
            writeSelector(selectors[i]);
            const auto &bytes = block("read-block").items;
            // legacy_quirk: a short MC read throws at the index-3 bounds check.
            // The reader skips the closing Wr_ECRAM(0, 4, 2) and publishes neither row.
            check(bytes.size() >= 4, "VRM EC read-block is missing index 3");
            for (const auto &byte : bytes) capture_json::uint(byte, 255);
            words[i] = capture_json::uint(bytes[2], 255) | (capture_json::uint(bytes[3], 255) << 8);
        }
        // Both readers use binary32 for the word products and binary64 for the LL calculation.
        const float scale = std::ldexp(1.0f, exponents[page]);
        rows[page].used = {{(static_cast<float>(minimum) * scale) * 1000.0f,
                            (static_cast<float>(maximum) * scale) * 1000.0f,
                            std::min(19.98, words[0] * 5.0 / 256.0),
                            static_cast<double>(words[1]), static_cast<double>(words[2]),
                            static_cast<double>(words[3])}};
        rows[page].textRaw = {{std::to_string(minimum), std::to_string(maximum), std::to_string(words[0])}};
    }
    if (!dual) writeSelector(0);
    if (includesEcGates) ecRam(2);
    check(next == transactions.items.size(), "Unexpected trailing VRM EC transaction");
    return rows;
}

W890VrmFields vrmFields(const VrmValues &decoded, const W890VrmControls &controls) {
    const auto &used = decoded.used;
    const auto iout = cvttsd2si(used[3]);
    const auto temp = cvttsd2si(used[4]);
    const auto bits = static_cast<std::uint32_t>(cvttsd2si(used[controls.slewWord]));
    const unsigned up = bits & 15u;
    const unsigned down = (bits >> 4) & 15u;
    static const char *const ioutItems[] = {"100%", "75%", "50%", "25%"};
    static const char *const tempItems[] = {"100%", "50%"};
    const auto widget = [](const char *type, unsigned n) -> std::string {
        return n == 1 ? type : std::string(type) + "_" + std::to_string(n);
    };
    const std::string prefix = controls.domain[0] ? std::string(controls.domain) + " / " : "";
    return {{
        {widget("comboBox", controls.firstCombo), prefix + "IOut Scale", std::to_string(iout),
            iout >= 0 && iout < 4 ? ioutItems[iout] : ""},
        {widget("comboBox", controls.firstCombo + 1), prefix + "Temp Scale", std::to_string(temp),
            temp >= 0 && temp < 2 ? tempItems[temp] : ""},
        {widget("comboBox", controls.firstCombo + 2), prefix + "DVID Slew Up", std::to_string(up),
            boardQtNumber((up + 1) * 2.5) + "mV/uS"},
        {widget("comboBox", controls.firstCombo + 3), prefix + "DVID Slew Down", std::to_string(down),
            down ? boardQtNumber(down * 0.25) + " of Up" : "Same as Up"},
        {widget("lineEdit", controls.firstEdit), prefix + "VMin", decoded.textRaw[0], std::to_string(cvttsd2si(used[0]))},
        {widget("lineEdit", controls.firstEdit + 1), prefix + "VMax", decoded.textRaw[1], std::to_string(cvttsd2si(used[1]))},
        {widget("lineEdit", controls.firstEdit + 2), prefix + "Gamer LL Override MOhms", decoded.textRaw[2], boardQtNumber(used[2])}
    }};
}

std::array<VrmValues, 2> readDualGamerValues(const Json &matrix) {
    check(matrix.kind == Json::Array, "Expected two rows from return_gamer_values_both");
    const auto require = [&](unsigned row, unsigned index) {
        if (row >= matrix.items.size())
            throw std::invalid_argument("return_gamer_values_both is missing row " + std::to_string(row));
        const auto &values = matrix.items[row];
        check(values.kind == Json::Array, "Expected a VRM row array");
        if (index >= values.items.size())
            throw std::invalid_argument("return_gamer_values_both row " + std::to_string(row) +
                                        " is missing index " + std::to_string(index));
    };
    // The original checks both rows before publishing any widget for this target.
    for (unsigned index : {0u, 1u, 3u, 4u}) {
        require(0, index);
        require(1, index);
    }
    require(1, 5);
    for (std::size_t row = 2; row < matrix.items.size(); ++row) {
        const auto &unused = matrix.items[row];
        check(unused.kind == Json::Array, "Expected a VRM row array");
        for (const auto &number : unused.items) capturedDouble(number);
    }
    return {{readGamerValues(matrix.items[0]), readGamerValues(matrix.items[1])}};
}

void refreshVrm(const Json &inputs, BoardPanelResult &result, W890VrmAddress address) {
    const bool hasTrace = inputs.has("ec_trace");
    if (address == W890VrmAddress::FaonFivra) {
        const auto rows = readW890DualVrmFields(inputs, address,
                                                {"FAON_1.0v_In", 13, 10, 4}, {"FIVRA_1.8V_In", 5, 4, 5});
        const auto &faon = rows[0];
        const auto &fivra = rows[1];
        for (unsigned i = 0; i < 4; ++i) {
            result.fields.push_back(faon[i]);
            result.fields.push_back(fivra[i]);
        }
        result.fields.insert(result.fields.end(), faon.begin() + 4, faon.end());
        result.fields.insert(result.fields.end(), fivra.begin() + 4, fivra.end());
        result.detail = "FAON_1.0v_In and FIVRA_1.8V_In (selector 0x78d). Raw combo values are requested indices.";
    } else {
        const auto row = hasTrace ? readVrmEcTrace(inputs.at("ec_trace"), address)[0]
                                  : readGamerValues(inputs.at("gamer_values"));
        const bool ehv = address == W890VrmAddress::Ehv;
        const auto fields = vrmFields(row, ehv ? W890VrmControls{"EHV_1.8v_In", 9, 7, 4}
                                               : W890VrmControls{"", 1, 1, 4});
        result.fields.assign(fields.begin(), fields.end());
        result.detail = ehv ? "EHV_1.8v_In (selector 0x78e)." : "VCore_1.8V_In (selector 0x78c).";
        result.detail += " Raw combo values are requested indices.";
    }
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

std::array<W890VrmFields, 2> readW890DualVrmFields(const Json &inputs, W890VrmAddress address,
                                                   const W890VrmControls &first, const W890VrmControls &second) {
    const auto rows = inputs.has("ec_trace") ? readVrmEcTrace(inputs.at("ec_trace"), address)
                                             : readDualGamerValues(inputs.at("gamer_values"));
    return {{vrmFields(rows[0], first), vrmFields(rows[1], second)}};
}

void decodeW890BoardAction(const std::string &action, const capture_json::Json &inputs,
                           BoardPanelResult &result) {
    if (action == "vrm-mc-refresh") {
        decodeW890McRefresh(inputs, result);
        return;
    }
    // Single-row VCore and EHV replies have the same vector layout. The
    // tagged EHV return identifies its source even outside the EC trace.
    const bool tagged = action == "vrm-ehv-refresh" && inputs.has("gamer_values");
    check(inputs.kind == Json::Object && inputs.members.size() == (tagged ? 2u : 1u),
          "Unexpected W890 capture inputs");
    if (tagged)
        check(capture_json::uint(inputs.at("selector"), 65535) == 0x78e, "Expected EHV VRM selector 0x78e");
    if (action == "vrm-refresh" || action == "vrm-dual-refresh" || action == "vrm-ehv-refresh") {
        result.panel = "w890_vrm_module";
        W890VrmAddress address = W890VrmAddress::Vcore;
        if (action == "vrm-dual-refresh") address = W890VrmAddress::FaonFivra;
        else if (action == "vrm-ehv-refresh") address = W890VrmAddress::Ehv;
        refreshVrm(inputs, result, address);
    } else if (action == "rails-refresh") {
        result.panel = "w890_mb";
        refreshRails(inputs, result);
    } else {
        throw std::invalid_argument("Unsupported W890 panel action");
    }
}
} }
