// SPDX-License-Identifier: GPL-2.0-only
#include "r5_wrx90_b.h"
#include "board_panel.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include "r5_trx50_a.h"
#include "r6_wrx90_b.h"

#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

bool boolean(const Json &value) {
    check(value.kind == Json::Boolean, "Expected a Boolean clock condition");
    return value.text == "true";
}

std::string text(const Json &edits, const char *key) {
    const auto &entry = edits.at(key);
    check(entry.kind == Json::String, "Expected the text of a clock edit");
    return entry.text;
}

std::string argument(double value) {
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << std::setprecision(std::numeric_limits<double>::max_digits10) << value;
    return stream.str();
}

void setter(const Json &inputs, BoardPanelResult &result, const char *control, const char *key,
            const char *label, double value) {
    bool accepted = true;
    if (inputs.has("accepts") && inputs.at("accepts").has(key))
        accepted = boolean(inputs.at("accepts").at(key));
    result.fields.emplace_back(control, label, argument(value),
                               accepted ? "Accepted by simulation" : "Rejected by simulation");
}

struct ClockEdit {
    const char *control, *label;
    std::string value;
    bool updated;
};

const Json *capturedReply(const Json &replies, const char *key, const char *helper,
                         const char *control, BoardPanelResult &result) {
    if (replies.has(key) && replies.at(key).kind != Json::Null) return &replies.at(key);
    result.fields.emplace_back(control, helper, "Return not captured", "Awaiting reply");
    result.detail = std::string("Capture ends in ") + helper;
    return nullptr;
}

bool readReply(const Json &replies, const char *key, const char *helper,
               const char *control, ClockEdit *edit, BoardPanelResult &result) {
    const auto *reply = capturedReply(replies, key, helper, control, result);
    if (!reply) return false;
    check(reply->kind == Json::Number, "Clock helper reply must be a number or null");
    const double value = boardQtToDouble(reply->text);
    result.fields.emplace_back(control, helper, argument(value), boardQtNumber(value));
    if (edit) {
        edit->updated = true;
        edit->value = boardQtNumber(value);
        result.fields.emplace_back(edit->control, edit->label, "QLineEdit::setText", edit->value);
    }
    return true;
}

void programClocks(const Json &inputs, bool d2, BoardPanelResult &result,
                   ClockEdit &clk1, ClockEdit &clk0) {
    Json empty;
    empty.kind = Json::Object;
    const auto &replies = inputs.has("clock_replies") ? inputs.at("clock_replies") : empty;
    check(replies.kind == Json::Object, "Expected independent clock helper replies");
    // legacy_quirk tr5_windows_clock_button_blank_clk1_reaches_setter.
    // The PE slot converts the CLK1 edit with a null success pointer even when empty.
    const double value1 = boardQtToDouble(clk1.value);
    if (!d2) {
        const bool traceSetter = inputs.has("fch_readback") && inputs.has("fch");
        std::uint32_t register10 = 0;
        if (traceSetter) {
            result.fields.emplace_back("clk1_setter", "Alternate CLK1 setter", argument(value1), "Entered");
            register10 = tr5ProgramInternalClock(value1, inputs, result);
        } else setter(inputs, result, "clk1_setter", "clk1", "Alternate CLK1 setter", value1);
        if (inputs.has("fch_readback"))
            clk1.updated = publishTr5FchClock(inputs.at("fch_readback"), result, clk1.value,
                                             traceSetter ? &register10 : nullptr);
        else readReply(replies, "clk1", "Alternate CLK1 readback", "clk1_readback", &clk1, result);
        return;
    }
    if (!readReply(replies, "before_clk1", "FD1 pre-read", "clk1_before", nullptr, result)) return;
    setter(inputs, result, "clk1_setter", "clk1", "FD1 setter", value1);
    const auto *sigReply = capturedReply(inputs, "scratch0", "Scratch0 signature", "scratch0_signature", result);
    if (!sigReply) return;
    const auto sig1 = capture_json::word(*sigReply);
    result.fields.emplace_back("scratch0_signature", "Signature", sigReply->text, sigReply->text);
    const auto *strap = capturedReply(inputs, "selector", "Clock selector", "clock_selector", result);
    if (!strap) return;
    const auto selector = capture_json::uint(*strap, UINT32_MAX);
    result.fields.emplace_back("clock_selector", "Clock selector", "", std::to_string(selector));
    if (tr5ManualScratch0Enabled(sig1)) {
        setter(inputs, result, "scratch0_setter", "scratch0", "Scratch0 from CLK1", value1);
        if (tr5ManualScratch1FromClk1(sig1, selector))
            setter(inputs, result, "scratch1_setter", "scratch1", "Scratch1 from CLK1", value1);
    }
    // QString::size(), before conversion, is the only gate on the FD0 setter.
    if (!clk0.value.empty()) {
        const double value0 = boardQtToDouble(clk0.value);
        setter(inputs, result, "clk0_setter", "clk0", "FD0 setter", value0);
        const auto *sig0Reply = capturedReply(inputs, "scratch1", "Scratch1 signature", "scratch1_signature", result);
        if (!sig0Reply) return;
        const auto sig0 = capture_json::word(*sig0Reply);
        result.fields.emplace_back("scratch1_signature", "Signature", sig0Reply->text, sig0Reply->text);
        if (tr5ManualScratch1FromClk0(sig0, selector))
            setter(inputs, result, "scratch1_setter", "scratch1", "Scratch1 from CLK0", value0);
    }
    if (!readReply(replies, "clk1", "FD1 readback", "clk1_readback", &clk1, result)) return;
    readReply(replies, "clk0", "FD0 readback", "clk0_readback", &clk0, result);
}
}

void decodeR5Wrx90B(const capture_json::Json &inputs, BoardPanelResult &result,
                    const std::map<std::string, std::string> *overrides) {
    const auto &os = inputs.at("original_os");
    result.panel = "tr5_mb2";
    if (inputs.has("fch_readback")) validateTr5FchApply(inputs);
    if (capture_json::equals(os, Json::String, "linux")) {
        check(!overrides || overrides->empty(), "The Linux close event has no clock edits");
        result.fields.emplace_back("qt_metacall", "Qt slot 3", "ELF 0xa79978", "closeEvent");
        return;
    }
    check(capture_json::equals(os, Json::String, "windows"), "Expected original_os windows or linux");
    const bool d2 = boolean(inputs.at("responds_at_d2"));
    const auto &edits = inputs.at("edits");
    const bool hasClk0 = edits.has("d1_6");
    check(edits.kind == Json::Object && (hasClk0 || !d2) && edits.members.size() == (hasClk0 ? 2u : 1u),
          "Expected the available original clock edits");
    ClockEdit clk1{"d1_5", "CLK1", text(edits, "d1_5"), false};
    ClockEdit clk0{"d1_6", "CLK0", hasClk0 ? text(edits, "d1_6") : "", false};
    if (overrides) {
        for (const auto &entry : *overrides) {
            check(entry.first == "d1_5" || (d2 && entry.first == "d1_6"), "Unavailable tr5_mb2 clock edit");
            (entry.first == "d1_5" ? clk1 : clk0).value = entry.second;
        }
    }
    if (inputs.has("accepts")) {
        const auto &accepts = inputs.at("accepts");
        check(accepts.kind == Json::Object, "Expected simulated clock setter outcomes");
        for (const auto &entry : accepts.members) {
            check(entry.first == "clk0" || entry.first == "clk1" ||
                  entry.first == "scratch0" || entry.first == "scratch1", "Unknown clock setter outcome");
            boolean(entry.second);
        }
    }
    result.panelTextEdits.push_back({clk1.control, clk1.label, clk1.value});
    if (d2) result.panelTextEdits.push_back({clk0.control, clk0.label, clk0.value});
    result.fields.emplace_back("qt_metacall", "Qt slot 3", "PE 0xce5a30", "Apply BCLK");
    programClocks(inputs, d2, result, clk1, clk0);
    if (!clk1.updated) result.fields.emplace_back(clk1.control, clk1.label, "Previous display", clk1.value);
    if (!clk0.updated) result.fields.emplace_back(clk0.control, clk0.label, "Previous display",
                                                  hasClk0 ? clk0.value : "Not captured", d2);
}
} }
