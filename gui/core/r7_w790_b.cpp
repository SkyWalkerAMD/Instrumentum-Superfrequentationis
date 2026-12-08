// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w790_b.h"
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
    const char *key, *caption, *edit, *label;
};
const Rail rails[] = {
    {"vcore", "VCore_1.8V_In", "lineEdit", "label_8"},
    {"fivra", "FIVRA_1.8V_In", "lineEdit_2", "label_9"}
};

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected W790 VCore/FIVRA object");
    for (const auto &entry : object.members)
        check(std::find(allowed.begin(), allowed.end(), entry.first) != allowed.end(),
              "Unknown W790 VCore/FIVRA capture member");
}

std::string text(const Json &value) {
    check(value.kind == Json::String, "Expected W790 VCore/FIVRA text");
    return value.text;
}

std::string hexByte(unsigned byte) {
    static const char digits[] = "0123456789abcdef";
    return {digits[byte >> 4], digits[byte & 15u]};
}

struct Reply {
    std::string hex;
    unsigned millivolts = 0;
};

Reply readReply(const Json &value) {
    Reply reply;
    if (value.kind == Json::Null) return reply;
    check(value.kind == Json::Array && value.items.size() == 4,
          "Expected four W790 readback bytes or null for an unobserved reply");
    std::array<unsigned, 4> bytes;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = capture_json::uint(value.items[i], 255);
        reply.hex += hexByte(bytes[i]);
    }
    const unsigned code = bytes[2] | ((bytes[3] & 15u) << 8);
    reply.millivolts = code == 0 ? 0u : 490u + 10u * code;
    return reply;
}

struct Trace {
    std::string entries;
    unsigned count = 0;
    const bool enabled;

    explicit Trace(bool enabled) : enabled(enabled) {}
    // All arguments are fixed event names, decimal numbers or bounded hex bytes.
    void add(const std::string &event) {
        if (!enabled) return;
        if (count++) entries += ',';
        entries += '[' + event + ']';
    }
};

std::array<std::string, 2> editorValues(const Json &edits, const std::map<std::string, std::string> *overrides) {
    keys(edits, {"lineEdit", "lineEdit_2"});
    std::array<std::string, 2> values;
    for (std::size_t i = 0; i < values.size(); ++i) {
        const char *name = rails[i].edit;
        if (edits.has(name)) values[i] = text(edits.at(name));
    }
    if (overrides) {
        for (const auto &item : *overrides) {
            check(item.first == rails[0].edit || item.first == rails[1].edit, "Unknown W790 VCore/FIVRA editor");
            check(item.second.size() <= BoardPanelCaptureMaxBytes, "W790 VCore/FIVRA override exceeds capture limit");
            values[item.first == rails[0].edit ? 0u : 1u] = item.second;
        }
    }
    return values;
}
}

void decodeR7W790B(const Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides) {
    const bool apply = result.action == "vcore-fivra-voltage-apply";
    check(result.board == "w790" && (apply || result.action == "vcore-fivra-voltage-refresh"),
          "Expected the W790 motherboard VCore/FIVRA voltage action");
    keys(inputs, {"source_build", "readbacks", "prior_labels", "edits", "include_trace"});
    const std::string build = text(inputs.at("source_build"));
    check(build == "linux-1506" || build == "windows-1506", "Unknown W790 VCore/FIVRA source build");
    check(inputs.has("edits") == apply && (apply || !overrides), "Only a voltage Apply capture contains editors");
    const auto &readbacks = inputs.at("readbacks");
    keys(readbacks, {"vcore", "fivra"});
    const std::array<Reply, 2> replies{{readReply(readbacks.at("vcore")), readReply(readbacks.at("fivra"))}};
    std::array<std::string, 2> prior{{"Not captured", "Not captured"}};
    if (inputs.has("prior_labels")) {
        const auto &labels = inputs.at("prior_labels");
        keys(labels, {"label_8", "label_9"});
        for (std::size_t i = 0; i < prior.size(); ++i)
            if (labels.has(rails[i].label)) prior[i] = text(labels.at(rails[i].label));
    }
    if (inputs.has("include_trace"))
        check(inputs.at("include_trace").kind == Json::Boolean, "Expected boolean W790 VCore/FIVRA trace option");
    Trace trace(inputs.has("include_trace") && inputs.at("include_trace").text == "true");
    result.panel = "w790_mb";
    std::string state = "returned", endpoint = "label_9";

    if (apply) {
        const auto edits = editorValues(inputs.at("edits"), overrides);
        for (std::size_t i = 0; i < edits.size(); ++i)
            result.panelTextEdits.emplace_back(rails[i].edit, rails[i].caption, edits[i]);
        trace.add("\"apply\"");
        for (std::size_t i = 0; i < edits.size(); ++i) {
            if (edits[i].empty()) continue;
            const Rail &rail = rails[i];
            const auto converted = boardQtEditNumber(edits[i], false);
            // legacy_quirk w790_mb_numeric_caller_limits_differ_by_os.
            const auto argument = build == "windows-1506" ? std::min<std::int64_t>(2800, converted) : converted;
            const std::string decimal = std::to_string(argument), page = std::to_string(i);
            result.fields.emplace_back(rail.edit, std::string(rail.caption) + " writer argument (mV)", edits[i], decimal);
            // The original writers were observed at normal voltages. The cap
            // probes stop before the CALL and provide only the caller argument.
            if (argument < 1700 || argument > 1900) {
                trace.add("\"caller_handoff\"," + page + "," + decimal);
                state = "caller_handoff";
                endpoint = rail.edit;
                break;
            }
            const auto code = static_cast<unsigned>((argument - 500) / 10 + 1);
            const std::string block = "0100" + hexByte(code) + "20";
            trace.add("\"writer_input\"," + page + "," + decimal);
            trace.add("\"gate\",0");
            trace.add("\"select\"," + page);
            trace.add("\"send\"," + page + ",\"" + block + "\"");
            trace.add("\"gate\",2");
            result.fields.emplace_back(std::string(rail.key) + "_write_grid", std::string(rail.caption) + " write code",
                                       block, std::to_string(code));
        }
        if (state == "returned") {
            result.fields.emplace_back("pushButton", "Write", "QMessageBox::information", "Applied!");
            trace.add("\"notice\",\"Write\",\"Applied!\"");
        }
    }
    if (state == "returned") {
        trace.add("\"refresh\"");
        for (std::size_t i = 0; i < replies.size(); ++i) {
            const std::string page = std::to_string(i);
            trace.add("\"gate\",0");
            trace.add("\"select\"," + page);
            trace.add("\"send\"," + page + ",\"00000020\"");
            if (replies[i].hex.empty()) {
                trace.add("\"await_reply\"," + page);
                state = "awaiting_capture";
                endpoint = rails[i].key;
                break;
            }
            trace.add("\"reply\"," + page + ",\"" + replies[i].hex + "\"");
            trace.add("\"gate\",2");
        }
        result.fields.emplace_back("vcore_fivra_ec_gate", "EC mode", "EC[4,0]", state == "returned" ? "2" : "0");
    }
    // The slot buffers both getters before setting either of these two labels.
    for (std::size_t i = 0; i < replies.size(); ++i) {
        const Rail &rail = rails[i];
        const bool published = state == "returned";
        const std::string displayed = published ? std::to_string(replies[i].millivolts) : prior[i];
        result.fields.emplace_back(rail.label, rail.caption, published ? replies[i].hex : "Previous display", displayed);
        if (published) trace.add("\"label\",\"" + std::string(rail.label) + "\",\"" + displayed + "\"");
    }
    result.fields.emplace_back("capture_state", "Capture state", endpoint, state);
    if (trace.enabled)
        result.fields.emplace_back("vcore_fivra_trace", "Ordered voltage events", "[" + trace.entries + "]",
                                   std::to_string(trace.count));
}
} }
