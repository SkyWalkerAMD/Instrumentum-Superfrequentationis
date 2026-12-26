// SPDX-License-Identifier: GPL-2.0-only
#include "r6_wrx90_b.h"
#include "board_panel.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include <cstdint>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

std::uint32_t capturedWord(const Json &value) {
    return value.kind == Json::String ? capture_json::word(value) : capture_json::uint(value, UINT32_MAX);
}

std::string hexWord(std::uint32_t value) {
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << "0x" << std::hex << std::setfill('0') << std::setw(8) << value;
    return stream.str();
}

void checkFchRoute(const Json &inputs) {
    check(capture_json::equals(inputs.at("original_os"), Json::String, "windows") &&
          capture_json::equals(inputs.at("responds_at_d2"), Json::Boolean, "false"),
          "The FCH readback requires the Windows tr5_mb2 missing-D2 branch");
    check(!inputs.has("clock_replies"), "Supply either the FCH read calls or the clock helper result");
    const auto &replies = inputs.at("fch_readback");
    check(replies.kind == Json::Array && replies.items.size() <= 2, "Expected at most two FCH read replies");
}

bool readField(const Json &replies, std::size_t position, const std::uint32_t *register10,
               unsigned &value, BoardPanelResult &result) {
    const char *control = position == 0 ? "fch_read_index" : "fch_read_fraction";
    const char *label = position == 0 ? "FCH+0x10 index [12:4]" : "FCH+0x10 fraction [28:25]";
    if (position >= replies.items.size()) {
        result.fields.emplace_back(control, label, "Return not captured", "Awaiting reply");
        result.detail = std::string("Capture ends in ") + label;
        return false;
    }
    const auto &call = replies.items[position];
    const bool device = call.has("device");
    check(call.kind == Json::Object && !(device && call.has("word")) &&
          call.members.size() == (call.has("word") || device ? 2u : 1u),
          "Expected the FCH status and at most one output source");
    const auto status = capturedWord(call.at("status"));
    if (device) check(register10 && capture_json::equals(call.at("device"), Json::Boolean, "true"),
                      "A device read requires the captured FCH register state");
    const bool wrote = device || (call.has("word") && call.at("word").kind != Json::Null);
    // legacy_quirk tr5_mb2_fch_clk1_ignores_read_status. PE 0x1e2dd4 and
    // 0x1e2e0d zero the destination before each callback; its status is discarded.
    const auto output = device ? *register10 : wrote ? capturedWord(call.at("word")) : 0u;
    value = position == 0 ? (output >> 4) & 0x1ffu : (output >> 25) & 0xfu;
    result.fields.emplace_back(control, label, "status=" + hexWord(status) +
                               (wrote ? " output=" + hexWord(output) : " output untouched (zero)"),
                               std::to_string(value));
    return true;
}
}

void validateTr5FchApply(const capture_json::Json &inputs) {
    checkFchRoute(inputs);
    check(!inputs.has("refused_mmio_writes") || inputs.has("fch"),
          "FCH write outcomes require the initial registers");
    check(!inputs.has("fch") || !inputs.has("accepts") || !inputs.at("accepts").has("clk1"),
          "Supply per-write outcomes for the captured FCH setter");
}

bool publishTr5FchClock(const capture_json::Json &replies, BoardPanelResult &result,
                       std::string &clk1Text, const std::uint32_t *register10) {
    // legacy_quirk tr5_mb2_fch_clk1_read_mixes_samples. PE 0x1e2de1 and
    // 0x1e2e12 read the same register twice, selecting different bit fields.
    unsigned index = 0, fraction = 0;
    if (!readField(replies, 0, register10, index, result) ||
        !readField(replies, 1, register10, fraction, result)) return false;
    const unsigned whole = index < 56u ? 96u + (index ^ 4u) : 151u;
    const double clock = whole + fraction / 16.0;
    clk1Text = boardQtNumber(clock);
    std::ostringstream raw;
    raw.imbue(std::locale::classic());
    raw << std::setprecision(8) << clock;
    result.fields.emplace_back("clk1_readback", "Alternate CLK1 readback", raw.str(), clk1Text);
    result.fields.emplace_back("d1_5", "CLK1", "QLineEdit::setText", clk1Text);
    return true;
}

void decodeTr5FchClockRefresh(const capture_json::Json &inputs, BoardPanelResult &result) {
    checkFchRoute(inputs);
    check(!inputs.has("refused_mmio_writes") && !inputs.has("accepts"),
          "The clock part of refresh has no FCH setter");
    const auto &edits = inputs.at("edits");
    const bool hasClk0 = edits.has("d1_6");
    check(edits.kind == Json::Object && edits.members.size() == (hasClk0 ? 2u : 1u) &&
          edits.at("d1_5").kind == Json::String && (!hasClk0 || edits.at("d1_6").kind == Json::String),
          "Expected the prior clock edit texts");
    std::string clk1 = edits.at("d1_5").text;
    const auto gate = capture_json::uint(inputs.at("refresh_clock_gate"), 255);
    const auto &replies = inputs.at("fch_readback");
    const auto register10 = inputs.has("fch") ? capturedWord(inputs.at("fch").at("10")) : 0u;
    result.panel = "tr5_mb2";
    result.fields.emplace_back("refresh_clock_gate", "Clock refresh gate", "PE 0xce67c6 [this+0x145]",
                               std::to_string(gate));
    const bool updated = gate && publishTr5FchClock(replies, result, clk1, inputs.has("fch") ? &register10 : nullptr);
    if (!updated) result.fields.emplace_back("d1_5", "CLK1", "Previous display", clk1);
    result.fields.emplace_back("d1_6", "CLK0", "Previous display",
                               hasClk0 ? edits.at("d1_6").text : "Not captured", false);
    // This store is downstream of the rest of the refresh, which can stop.
    // A capture of the clock prefix alone cannot attest that the store ran.
    if (inputs.has("refresh_tail_reached")) {
        const auto &tail = inputs.at("refresh_tail_reached");
        check(tail.kind == Json::Boolean, "Expected an observed refresh-tail condition");
        if (tail.text == "true") {
            check(gate == 0 || updated, "A pending clock read cannot have reached the refresh tail");
            result.fields.emplace_back("refresh_clock_gate_after", "Gate after refresh",
                                       "PE 0xce746d [this+0x145]", "0");
        }
    }
}
} }
