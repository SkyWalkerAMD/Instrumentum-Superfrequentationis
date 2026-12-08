// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w790_platform.h"
#include "bounded_json.h"
#include "r7_w790_a.h"
#include "r7_w790_b.h"

#include <algorithm>
#include <array>
#include <initializer_list>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Edits = std::map<std::string, std::string>;

struct Rail {
    const char *name, *editor, *grid, *label;
};
const std::array<Rail, 4> rails{{
    {"vcore", "lineEdit",   "vcore_write_grid", "label_8"},
    {"fivra", "lineEdit_2", "fivra_write_grid", "label_9"},
    {"faon",  "lineEdit_3", "faon_grid_index",  "label_10"},
    {"ehv",   "lineEdit_4", "ehv_grid_index",   "label_11"}
}};

void checkKeys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected W790 voltage capture object");
    for (const auto &entry : object.members)
        check(std::find(allowed.begin(), allowed.end(), entry.first) != allowed.end(), "Unknown W790 voltage capture member");
}

// Each pair owns its edition-specific Qt conversion, normal writer arithmetic and label scaling.
// The motherboard slot owns the order across both controllers and the shared publication boundary.
BoardPanelResult decodePair(const Json &inputs, const Edits *overrides, std::size_t first) {
    Json pair;
    pair.kind = Json::Object;
    pair.members["source_build"] = inputs.at("source_build");
    auto &edits = pair.members["edits"];
    auto &reads = pair.members["readbacks"];
    edits.kind = reads.kind = Json::Object;
    Edits selected;
    for (std::size_t i = first; i < first + 2; ++i) {
        const auto &rail = rails[i];
        reads.members[rail.name] = inputs.at("readbacks").at(rail.name);
        if (inputs.at("edits").has(rail.editor)) edits.members[rail.editor] = inputs.at("edits").at(rail.editor);
        if (overrides && overrides->count(rail.editor)) selected.emplace(rail.editor, overrides->at(rail.editor));
    }
    BoardPanelResult result;
    result.board = "w790";
    result.action = first == 0 ? "vcore-fivra-voltage-apply" : "faon-ehv-voltage-apply";
    const auto decode = first == 0 ? decodeR7W790B : decodeR7W790A;
    decode(pair, result, &selected);
    return result;
}

const BoardPanelField &field(const BoardPanelResult &pair, const char *control) {
    const auto it = std::find_if(pair.fields.begin(), pair.fields.end(), [control](const BoardPanelField &value) {
        return value.control == control;
    });
    check(it != pair.fields.end(), "Incomplete W790 voltage pair projection");
    return *it;
}

BoardPanelField capturedReply(const Json &value, const Rail &rail, const std::string &caption) {
    // Both pair decoders have already checked all four byte arrays, including any after a missing reply.
    static const char digits[] = "0123456789abcdef";
    std::array<unsigned, 4> bytes;
    std::string hex;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = capture_json::uint(value.items[i], 255);
        hex += digits[bytes[i] >> 4];
        hex += digits[bytes[i] & 15u];
    }
    const unsigned code = bytes[2] | ((bytes[3] & 15u) << 8);
    return {std::string(rail.name) + "_reply", caption + " readback code", hex, std::to_string(code)};
}
}

void decodeR7W790Platform(const Json &inputs, BoardPanelResult &result, const Edits *overrides) {
    check(result.board == "w790" && result.action == "mb-voltage-apply", "Expected W790 motherboard voltage Apply");
    checkKeys(inputs, {"source_build", "edits", "readbacks", "prior_labels"});
    checkKeys(inputs.at("edits"), {"lineEdit", "lineEdit_2", "lineEdit_3", "lineEdit_4"});
    const auto &reads = inputs.at("readbacks");
    checkKeys(reads, {"vcore", "fivra", "faon", "ehv"});
    std::array<std::string, 4> prior{{"Not captured", "Not captured", "Not captured", "Not captured"}};
    if (inputs.has("prior_labels")) {
        const auto &labels = inputs.at("prior_labels");
        checkKeys(labels, {"label_8", "label_9", "label_10", "label_11"});
        for (std::size_t i = 0; i < rails.size(); ++i) {
            if (!labels.has(rails[i].label)) continue;
            const auto &value = labels.at(rails[i].label);
            check(value.kind == Json::String, "Expected W790 previous label text");
            prior[i] = value.text;
        }
    }
    if (overrides) {
        for (const auto &entry : *overrides)
            check(std::any_of(rails.begin(), rails.end(), [&entry](const Rail &r){ return entry.first == r.editor; }),
                  "Unknown W790 motherboard voltage editor");
    }

    const std::array<BoardPanelResult, 2> pairs{{decodePair(inputs, overrides, 0), decodePair(inputs, overrides, 2)}};
    result.panel = "w790_mb";
    for (const auto &pair : pairs)
        result.panelTextEdits.insert(result.panelTextEdits.end(), pair.panelTextEdits.begin(), pair.panelTextEdits.end());

    std::string state = "returned", endpoint = "w790_mb::refresh";
    for (std::size_t i = 0; i < rails.size(); ++i) {
        if (result.panelTextEdits[i].value.empty()) continue;
        const auto &rail = rails[i];
        const auto &pair = pairs[i / 2];
        const auto &boundary = field(pair, "capture_state");
        result.fields.push_back(field(pair, rail.editor));
        if (boundary.display == "caller_handoff" && boundary.raw == rail.editor) {
            state = boundary.display;
            endpoint = boundary.raw;
            break;
        }
        result.fields.push_back(field(pair, rail.grid));
    }
    if (state == "returned") {
        result.fields.push_back(field(pairs[0], "pushButton"));
        result.fields.push_back(field(pairs[1], "refresh"));
        for (std::size_t i = 0; i < rails.size(); ++i) {
            const auto &rail = rails[i];
            const auto &value = reads.at(rail.name);
            if (value.kind == Json::Null) {
                state = "awaiting_capture";
                endpoint = rail.name;
                break;
            }
            result.fields.push_back(capturedReply(value, rail, result.panelTextEdits[i].label));
        }
    }
    // The original refresh buffers all four readings before it sets any of these four QLabels.
    for (std::size_t i = 0; i < rails.size(); ++i) {
        if (state == "returned") result.fields.push_back(field(pairs[i / 2], rails[i].label));
        else result.fields.emplace_back(rails[i].label, result.panelTextEdits[i].label, "Previous display", prior[i]);
    }
    result.fields.emplace_back("capture_state", "Capture boundary", endpoint, state);
    if (state == "caller_handoff") result.detail = "The capture ends at the voltage setter argument for " + endpoint + ".";
    else if (state == "awaiting_capture") result.detail = "Refresh is waiting for the captured " + endpoint + " reply.";
    else result.detail = "The first Apply shows four independent captured voltage readings in millivolts.";
}
} }
