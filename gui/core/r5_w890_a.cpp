// SPDX-License-Identifier: GPL-2.0-only
#include "r5_w890_a.h"
#include "board_qt_integer.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include "r4_w890_a.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Words = std::array<unsigned, 6>;
constexpr std::array<const char *, 6> fields{{"vmin", "vmax", "loadline", "iout", "temp", "dvid"}};
constexpr std::array<unsigned, 6> commands{{0x2b, 0x24, 7, 1, 2, 5}};

int signedNumber(Json node) {
    check(node.kind == Json::Number && !node.text.empty(), "Expected a signed MC integer");
    const bool negative = node.text.front() == '-';
    if (negative) node.text.erase(0, 1);
    const unsigned magnitude = capture_json::uint(node, negative ? 2147483648u : 2147483647u);
    if (magnitude == 2147483648u) return std::numeric_limits<int>::min();
    const int value = static_cast<int>(magnitude);
    return negative ? -value : value;
}

unsigned lowWord(double value) {
    // CVTTSS2SI / CVTTSD2SI r32 give INT_MIN on an unrepresentable result;
    // the subsequent MOVZX reads only AX, so that case contributes zero.
    const double whole = std::trunc(value);
    if (!(whole >= -2147483648.0 && whole <= 2147483647.0)) return 0;
    return static_cast<std::uint16_t>(static_cast<std::int32_t>(whole));
}

struct Device {
    std::array<Words, 2> pages{};
    unsigned selected, gate;
    int exponent;
    // One policy per attempted transfer, indexed by VMin through DVID.
    using Refusals = std::array<bool, 6>;
    Refusals stop{}, select{}, data{}, clear{}, restore{};
};

Device readDevice(const Json &input) {
    check(input.kind == Json::Object && input.members.size() == (input.has("reject") ? 5u : 4u),
          "Expected the independent simulated 0x80 device");
    Device device{};
    device.selected = capture_json::uint(input.at("selected_page"), 1);
    device.gate = capture_json::uint(input.at("initial_gate"), 255);
    device.exponent = signedNumber(input.at("vout_exponent"));
    check(device.exponent >= -32 && device.exponent < 0, "Expected 0x80 VOUT exponent -32..-1");
    const auto &pages = input.at("pages");
    check(pages.kind == Json::Array && pages.items.size() == 2, "Expected two 0x80 pages");
    for (std::size_t p = 0; p < device.pages.size(); ++p) {
        const auto &page = pages.items[p];
        check(page.kind == Json::Array && page.items.size() == fields.size(), "Expected six words for an MC page");
        for (std::size_t i = 0; i < fields.size(); ++i)
            device.pages[p][i] = capture_json::uint(page.items[i], 65535);
    }
    if (input.has("reject")) {
        const auto &reject = input.at("reject");
        check(reject.kind == Json::Object, "Expected named MC transfer refusal policies");
        const std::map<std::string, Device::Refusals *> policies{
            {"stop", &device.stop}, {"select", &device.select}, {"data", &device.data},
            {"clear", &device.clear}, {"restore", &device.restore}};
        for (const auto &policy : reject.members) {
            const auto found = policies.find(policy.first);
            check(found != policies.end() && policy.second.kind == Json::Array, "Unknown MC transfer refusal policy");
            for (const auto &name : policy.second.items) {
                const auto field = std::find(fields.begin(), fields.end(), name.text);
                check(name.kind == Json::String && field != fields.end(), "Unknown MC refusal field");
                const auto slot = static_cast<std::size_t>(field - fields.begin());
                check(!(*found->second)[slot] && (policy.first != "clear" || slot >= 2),
                      "Duplicate or inapplicable MC refusal");
                (*found->second)[slot] = true;
            }
        }
    }
    return device;
}

struct Form {
    std::array<std::string, 3> edits;
    std::array<int, 4> combos;
};

Form readForm(const Json &inputs, unsigned row, BoardPanelResult &result,
              const std::map<std::string, std::string> *overrides) {
    const auto names = w890McControlNames(row);
    const auto &edits = inputs.at("edits");
    const auto &combos = inputs.at("combos");
    Form form{};
    check(edits.kind == Json::Object && edits.members.size() == form.edits.size() &&
          combos.kind == Json::Object && combos.members.size() == form.combos.size(), "Expected seven selected-row MC controls");
    for (std::size_t i = 0; i < names.size(); ++i) {
        const std::string &key = names[i];
        const auto &node = (i < 3 ? edits : combos).at(key.c_str());
        const std::string *replacement = nullptr;
        if (overrides) {
            const auto it = overrides->find(key);
            if (it != overrides->end()) replacement = &it->second;
        }
        if (i < 3) {
            check(node.kind == Json::String, "Expected MC edit text");
            form.edits[i] = replacement ? *replacement : node.text;
            result.w890McEdits[key] = form.edits[i];
        } else {
            const auto n = i - 3;
            int index = signedNumber(node);
            if (replacement) {
                // A user override selects an actual item or clears the combo.
                index = -2;
                for (int allowed = -1; allowed <= W890McMaximumIndices[n]; ++allowed)
                    if (*replacement == std::to_string(allowed)) index = allowed;
                check(index >= -1, "MC combo override outside the original list");
            }
            form.combos[n] = index;
            result.w890McEdits[key] = std::to_string(index);
        }
    }
    if (overrides) for (const auto &entry : *overrides)
        check(result.w890McEdits.count(entry.first) != 0, "MC override belongs to another row or control");
    return form;
}

std::string pageWords(const Words &words) {
    std::string out;
    for (unsigned value : words) {
        if (!out.empty()) out += ",";
        out += std::to_string(value);
    }
    return out;
}

const char *outcome(bool refused) { return refused ? " refused" : " accepted"; }

void writeField(Device &device, unsigned row, std::size_t i, unsigned value, BoardPanelResult &result) {
    if (!device.stop[i]) device.gate = 0;
    if (!device.select[i]) device.selected = row;
    if (!device.data[i]) device.pages[device.selected][i] = value;
    const std::string data = i < 2 ? (i == 0 ? "0x2b " : "0x24 ") + std::to_string(value) :
        "0xcd [1," + std::to_string(commands[i]) + "," + std::to_string(value & 255u) + "," +
        std::to_string(value >> 8) + "]";
    const std::string trace = std::string("EC[4,0]=0") + outcome(device.stop[i]) + ", 0x80 select " +
        std::to_string(row) + outcome(device.select[i]) + ", active page " + std::to_string(device.selected) +
        ", " + data + outcome(device.data[i]) + (i < 2 ? "" : std::string(", 0xcd [0,0,0,0]") + outcome(device.clear[i])) +
        ", EC[4,0]=2" + outcome(device.restore[i]);
    if (!device.restore[i]) device.gate = 2;
    result.fields.emplace_back(std::string("mc_write_") + fields[i], fields[i], std::to_string(value), trace);
}

}

void checkW890ShortVrmTrace(const Json &refresh) {
    const auto &events = refresh.at("ec_trace").at("transactions").items;
    for (const auto &event : events) {
        if (event.at("op").text != "read-block") continue;
        const auto &bytes = event.at("bytes");
        if (bytes.items.size() >= 4) continue;
        check(&event == &events.back(), "Unexpected transactions after the original VRM short-block exception");
        for (const auto &byte : bytes.items) capture_json::uint(byte, 255);
        return;
    }
    throw std::invalid_argument("Missing short VRM block");
}

std::array<std::string, 7> w890McControlNames(unsigned row) {
    check(row <= 1, "Unknown MC row");
    std::array<std::string, 7> names;
    for (unsigned i = 0; i < 3; ++i) names[i] = "lineEdit_" + std::to_string(13 + 3 * row + i);
    for (unsigned i = 0; i < 4; ++i) names[3 + i] = "comboBox_" + std::to_string(17 + 4 * row + i);
    return names;
}

unsigned w890BaseVoltageWord(const std::string &edit, int exponent) {
    check(exponent >= -32 && exponent < 0, "Expected base-writer VOUT exponent -32..-1");
    const auto u = boardQtEditNumber(edit, false);
    const auto signedValue = u <= 2147483647 ? u : u - INT64_C(4294967296);
    const float volts = static_cast<float>(signedValue) / 1000.0f;
    return lowWord(volts / std::ldexp(1.0f, exponent));
}

unsigned w890GamerLoadlineWord(const std::string &edit) {
    const double ll = boardQtToDouble(edit);
    return ll > 19.98 ? 0x03feu : lowWord(ll * 256.0 / 5.0);
}

std::array<unsigned, 3> w890GamerComboWords(const std::array<int, 4> &indices) {
    // legacy_quirk w890_mc_apply_negative_combo_serializes_ffff: the base
    // writers cap only the upper IOut/Temp index. A cleared combo sends ffff.
    return {{static_cast<std::uint16_t>(std::min(indices[0], 3)), static_cast<std::uint16_t>(std::min(indices[1], 1)),
             (static_cast<unsigned>(indices[2]) & 15u) | ((static_cast<unsigned>(indices[3]) & 15u) << 4)}};
}

void decodeR5W890A(const Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides) {
    check(inputs.kind == Json::Object && inputs.members.size() == 5, "Expected an MC Apply capture");
    const unsigned row = capture_json::uint(inputs.at("row"), 1);
    result.w890McRow = static_cast<int>(row);
    const Form form = readForm(inputs, row, result, overrides);
    Device device = readDevice(inputs.at("base_0x80"));

    // legacy_quirk w890_mc_apply_writes_base_0x80_refreshes_0xac:
    // the same object holds two addresses. Both button slots call the base
    // writers (+8, VOUT exponent +0x1d4); the refresh reads the derived +0x20a.
    result.panel = "w890_vrm_module";
    result.fields.emplace_back("mc_write_address", "Base writer address", "128", "0x80");
    for (std::size_t i = 0; i < form.edits.size(); ++i) {
        if (form.edits[i].empty()) continue;
        const unsigned encoded = i < 2 ? w890BaseVoltageWord(form.edits[i], device.exponent)
                                       : w890GamerLoadlineWord(form.edits[i]);
        writeField(device, row, i, encoded, result);
    }
    const auto encoded = w890GamerComboWords(form.combos);
    for (std::size_t i = 0; i < encoded.size(); ++i)
        writeField(device, row, i + 3, encoded[i], result);
    for (unsigned p = 0; p < 2; ++p)
        result.fields.emplace_back("mc_base_page_" + std::to_string(p), "0x80 page " + std::to_string(p),
                                   pageWords(device.pages[p]), "VMin, VMax, LL, IOut, Temp, DVID");
    result.fields.emplace_back("mc_base_active_page", "0x80 retained page", std::to_string(device.selected), "");
    result.fields.emplace_back("mc_gate_after_writes", "EC bank 4 register 0 after writes", std::to_string(device.gate), "");
    // legacy_quirk w890_mc_apply_notice_precedes_unconfirmed_refresh: the
    // original displays the modal after returning writers, before any readback.
    result.fields.emplace_back(row ? "pushButton_5" : "pushButton_6", "Write", "", "Applied!");
    result.fields.emplace_back("mc_refresh_address", "Derived refresh address", "172", "0xac");
    const auto &refresh = inputs.at("refresh_0xac");
    BoardPanelResult readback;
    try {
        decodeW890McRefresh(refresh, readback);
    } catch (const std::invalid_argument &error) {
        if (std::string(error.what()) != "VRM EC read-block is missing index 3") throw;
        checkW890ShortVrmTrace(refresh);
        const auto &events = refresh.at("ec_trace").at("transactions").items;
        unsigned page = 0;
        for (const auto &event : events)
            if (event.at("op").text == "write-byte") page = capture_json::uint(event.at("value"), 1);
        // The read sequence checked by decodeW890McRefresh places the CD
        // selector immediately before its returned block.
        const unsigned selector = capture_json::uint(events[events.size() - 2].at("bytes").items[1], 255);
        const auto length = events.back().at("bytes").items.size();
        result.fields.emplace_back("mc_refresh_state", "MC refresh", "short-block",
            "MC_VDD" + std::to_string(page) + " selector " + std::to_string(selector) + " returned " +
            std::to_string(length) + " byte(s); index 3 missing, neither MC row updated");
        result.fields.emplace_back("mc_refresh_gate", "EC bank 4 register 0 at MC range exception", "0", "Restore skipped");
        result.detail = "Applied! already shown. The short 0xac block stops MC refresh before the EC restore and row setters.";
        return;
    }
    result.fields.insert(result.fields.end(), readback.fields.begin(), readback.fields.end());
    if (refresh.has("ec_trace"))
        result.fields.emplace_back("mc_refresh_gate", "EC bank 4 register 0 after MC reads", "2", "Restore observed");
    result.fields.emplace_back("mc_refresh_state", "MC refresh", "complete", "Both MC rows updated");
    result.detail = "MC Apply writes the independent 0x80 pages, shows Applied!, then refreshes both MC rows from 0xac.";
}
} }
