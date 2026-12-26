// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w790_a.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <initializer_list>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

struct Rail {
    const char *key, *editor, *caption, *label;
    unsigned base, step, windowsLimit, normalLow, normalHigh;
};

const std::array<Rail, 2> rails{{
    {"faon", "lineEdit_3", "FAON_1.0v_In", "label_10", 250, 5, 1800, 950, 1100},
    {"ehv", "lineEdit_4", "EHV_1.8v_In", "label_11", 500, 10, 2800, 1700, 1900}
}};

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected W790 FAON/EHV capture object");
    for (const auto &member : object.members)
        check(std::find(allowed.begin(), allowed.end(), member.first) != allowed.end(),
              "Unknown W790 FAON/EHV capture member");
}

const std::string &text(const Json &value) {
    check(value.kind == Json::String, "Expected W790 FAON/EHV text");
    return value.text;
}

struct Reply {
    std::string hex;
    unsigned code = 0;
};

Reply readReply(const Json &value) {
    Reply reply;
    if (value.kind == Json::Null) return reply;
    check(value.kind == Json::Array && value.items.size() == 4, "Expected a four-byte FAON/EHV reply or null");
    static const char hex[] = "0123456789abcdef";
    std::array<unsigned, 4> bytes;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = capture_json::uint(value.items[i], 255);
        reply.hex += hex[bytes[i] >> 4];
        reply.hex += hex[bytes[i] & 15u];
    }
    reply.code = bytes[2] | ((bytes[3] & 15u) << 8);
    return reply;
}

using Edits = std::map<std::string, std::string>;

std::array<std::string, 2> readEdits(const Json &source, const Edits *overrides) {
    keys(source, {"lineEdit_3", "lineEdit_4"});
    if (overrides)
        for (const auto &entry : *overrides)
            check(entry.first == "lineEdit_3" || entry.first == "lineEdit_4", "Unknown W790 FAON/EHV editor");
    std::array<std::string, 2> values;
    for (std::size_t i = 0; i < rails.size(); ++i) {
        const char *name = rails[i].editor;
        if (source.has(name)) values[i] = text(source.at(name));
        if (overrides && overrides->count(name)) values[i] = overrides->at(name);
        check(values[i].size() <= BoardPanelCaptureMaxBytes, "W790 FAON/EHV editor exceeds capture size");
    }
    return values;
}

void retainLabels(BoardPanelResult &result, const Json *prior) {
    if (prior)
        for (const auto &rail : rails)
            result.fields.emplace_back(rail.label, rail.caption, "", prior->at(rail.label).text);
}
}

void decodeR7W790A(const Json &inputs, BoardPanelResult &result, const Edits *overrides) {
    const bool apply = result.action == "faon-ehv-voltage-apply";
    check(result.board == "w790" && (apply || result.action == "faon-ehv-voltage-refresh"),
          "Expected W790 board FAON/EHV voltage action");
    keys(inputs, {"source_build", "readbacks", "prior_labels", "edits"});
    const auto &build = text(inputs.at("source_build"));
    check(build == "linux-1506" || build == "windows-1506", "Unknown W790 FAON/EHV source build");
    const auto &reads = inputs.at("readbacks");
    keys(reads, {"faon", "ehv"});
    const std::array<Reply, 2> replies{{readReply(reads.at("faon")), readReply(reads.at("ehv"))}};
    const Json *prior = inputs.has("prior_labels") ? &inputs.at("prior_labels") : nullptr;
    if (prior) {
        keys(*prior, {"label_10", "label_11"});
        for (const auto &rail : rails) text(prior->at(rail.label));
    }
    check(apply || (!inputs.has("edits") && !overrides), "FAON/EHV refresh has no editable controls");
    result.panel = "w790_mb";
    if (apply) {
        const auto edits = readEdits(inputs.at("edits"), overrides);
        for (std::size_t i = 0; i < rails.size(); ++i)
            result.panelTextEdits.emplace_back(rails[i].editor, rails[i].caption, edits[i]);
        for (std::size_t i = 0; i < rails.size(); ++i) {
            if (edits[i].empty()) continue;
            const auto &rail = rails[i];
            const auto parsed = static_cast<unsigned>(boardQtEditNumber(edits[i], false));
            // legacy_quirk w790_mb_numeric_caller_limits_differ_by_os. PE uses unsigned CMOVA.
            const unsigned caller = build == "windows-1506" ? std::min(parsed, rail.windowsLimit) : parsed;
            result.fields.emplace_back(rail.editor, std::string(rail.caption) + " caller argument (mV)",
                                       edits[i], std::to_string(caller));
            if (caller < rail.normalLow || caller > rail.normalHigh) {
                result.fields.emplace_back("capture_state", "Capture boundary", rail.editor, "caller_handoff");
                retainLabels(result, prior);
                result.detail = "The capture ends at the voltage setter argument.";
                return;
            }
            // The original normal-input arithmetic was replayed independently. No payload is built.
            const unsigned index = 1u + (caller - rail.base) / rail.step;
            result.fields.emplace_back(std::string(rail.key) + "_grid_index", "Simulated voltage grid index",
                                       std::to_string(caller), std::to_string(index));
        }
        // legacy_quirk applied_after_discard. The notice precedes refresh even with both editors empty.
        result.fields.emplace_back("pushButton", "Write", "QMessageBox::information", "Applied!");
    }
    result.fields.emplace_back("refresh", "Refresh", "w790_mb::refresh", "Refresh");
    for (std::size_t i = 0; i < rails.size(); ++i) {
        const auto &rail = rails[i];
        const auto &reply = replies[i];
        if (reply.hex.empty()) {
            result.fields.emplace_back("capture_state", "Capture boundary", rail.key, "awaiting_capture");
            retainLabels(result, prior);
            result.detail = std::string("Refresh awaits the captured ") + rail.caption + " reply.";
            return;
        }
        result.fields.emplace_back(std::string(rail.key) + "_reply", std::string(rail.caption) + " readback code",
                                   reply.hex, std::to_string(reply.code));
    }
    // Both original getters finish before either QLabel receives its decimal text.
    for (std::size_t i = 0; i < rails.size(); ++i) {
        const auto &rail = rails[i];
        const unsigned code = replies[i].code;
        const unsigned mv = code == 0 ? 0u : rail.base + (code - 1u) * rail.step;
        result.fields.emplace_back(rail.label, rail.caption, std::to_string(code), std::to_string(mv));
    }
    result.fields.emplace_back("capture_state", "Capture boundary", "w790_mb::refresh", "returned");
    result.detail = apply ? "Apply simulates the voltage setters. Both labels show independent captured readings in millivolts."
                          : "Both labels show the independent captured readings in millivolts.";
}
} }
