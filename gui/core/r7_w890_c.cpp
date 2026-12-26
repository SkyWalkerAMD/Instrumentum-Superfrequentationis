// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w890_c.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <iomanip>
#include <initializer_list>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using Edits = std::map<std::string, std::string>;

struct Row {
    const char *key, *caption, *label, *editor, *normalAddress, *alternateAddress;
    unsigned page, setter;
};

// w890_mb::refresh and on_pushButton_2_clicked. FIVRA and FAON share one
// controller on different pages. The secondary button also visits blank OCP edits.
const std::array<Row, 4> rows{{
    {"vcore", "VCore LL", "label_24", "lineEdit_12", "0xa0", "0xa0", 0, 7},
    {"fivra", "FIVRA LL", "label_25", "lineEdit_13", "0xa4", "0xb0", 1, 8},
    {"faon",  "FAON LL",  "label_44", "lineEdit_20", "0xa4", "0xb0", 0, 11},
    {"ehv",   "EHV LL",   "label_45", "lineEdit_21", "0xa8", "0xb4", 0, 12}
}};
const unsigned gnrWords[]   = {0xc86d, 0xc853, 0xc849, 0xc83d, 0xc831, 0xc820, 0xc811, 0xc800};
const unsigned page0Words[] = {0xc8e0, 0xc8bb, 0xc88d, 0xc87e, 0xc85e, 0xc83f, 0xc826, 0xc802};
const unsigned page1Words[] = {0xd040, 0xc86d, 0xc860, 0xc84d, 0xc83a, 0xc826, 0xc813, 0xc802};
const unsigned cdFloors[] = {90, 75, 52, 50, 36, 21, 11};
// legacy_quirk w890_board_a0_ll_quantization_changes_levels_one_and_two:
// the original truncates the first two requested slopes to 89 and 74.
const unsigned a0CdCodes[] = {89, 74, 56, 50, 37, 25, 15, 0};
const char *const a0Slopes[] = {"1.75", "1.46", "1.1", "0.98", "0.73", "0.49", "0.3", "0.01"};

void keys(const Json &value, std::initializer_list<const char *> allowed) {
    check(value.kind == Json::Object, "Expected a W890 motherboard load-line object");
    for (const auto &entry : value.members)
        check(std::find(allowed.begin(), allowed.end(), entry.first) != allowed.end(),
              "Unknown W890 motherboard load-line member");
}

const std::string &text(const Json &value) {
    check(value.kind == Json::String, "Expected W890 motherboard load-line text");
    return value.text;
}

unsigned levelFromWord(unsigned word, const unsigned *floors) {
    for (unsigned i = 0; i < 7; ++i)
        if (word >= floors[i]) return i + 1;
    return 8;
}

std::string target(const Row &row, bool alternate) {
    return std::string(row.caption) + " / " + (alternate ? row.alternateAddress : row.normalAddress) +
           " page " + std::to_string(row.page);
}

std::string slope(unsigned code) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setprecision(10) << std::min(19.98, static_cast<double>(code) * 5.0 / 256.0);
    return out.str();
}

struct Reading {
    unsigned primary, level;
};

Reading readRow(const Json &input, const Row &row, bool vcore, bool gnr, bool alternate, BoardPanelResult &result) {
    const std::string key(row.key), route = target(row, alternate);
    if (vcore && gnr) {
        keys(input, {"word28"});
        const unsigned word = uint(input.at("word28"), 65535);
        const auto number = std::to_string(word);
        result.fields.emplace_back(key + "_word28_read", route + " / word 0x28", number, number);
        return {word, levelFromWord(word, gnrWords)};
    }
    keys(input, {"cd_reply", "word28"});
    const auto &reply = input.at("cd_reply");
    check(reply.kind == Json::Array && reply.items.size() == 4, "Expected one complete four-byte load-line CD reply");
    std::array<unsigned, 4> bytes;
    const char hex[] = "0123456789abcdef";
    std::string wire;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = uint(reply.items[i], 255);
        wire += hex[bytes[i] >> 4];
        wire += hex[bytes[i] & 15u];
    }
    const unsigned code = bytes[2] | (bytes[3] << 8);
    const auto number = std::to_string(code);
    unsigned level = levelFromWord(code, cdFloors);
    const bool extra = vcore && level == 8;
    check(input.has("word28") == extra, "The secondary A0 word belongs only to a low non-GNR CD reading");
    result.fields.emplace_back(key + "_cd_read", route + " / CD reply", wire, number);
    result.fields.emplace_back(key + "_cd_slope", std::string(row.caption) + " decoded slope", number, slope(code));
    if (extra) {
        // legacy_quirk w890_board_a0_low_ll_extra_read_can_leave_gate_closed:
        // only the 0xd013 arm restores this getter's extra gate before FIVRA.
        const unsigned word = uint(input.at("word28"), 65535);
        const bool restored = word == 0xd013;
        if (restored) level = 7;
        result.fields.emplace_back("vcore_secondary_word28", route + " / secondary word 0x28",
                                   std::to_string(word), std::to_string(level));
        result.fields.emplace_back("vcore_secondary_gate", "A0 gate at load-line getter return",
                                   restored ? "2" : "0", restored ? "restored" : "closed");
    }
    return {code, level};
}

unsigned editLevel(const std::string &value) {
    check(value.size() <= BoardPanelCaptureMaxBytes, "W890 load-line editor exceeds the capture limit");
    const auto level = boardQtEditNumber(value, false);
    check(level >= 1 && level <= 8, "W890 motherboard load-line edits require a level from 1 through 8");
    return static_cast<unsigned>(level);
}

void applyRows(const Json &inputs, bool gnr, bool alternate, const Edits *overrides, BoardPanelResult &result) {
    const auto &edits = inputs.at("edits");
    keys(edits, {"lineEdit_12", "lineEdit_13", "lineEdit_20", "lineEdit_21"});
    const Json *second = inputs.has("second_edits") ? &inputs.at("second_edits") : nullptr;
    if (second) keys(*second, {"lineEdit_12", "lineEdit_13", "lineEdit_20", "lineEdit_21"});
    if (overrides)
        for (const auto &entry : *overrides)
            check(edits.members.count(entry.first) != 0, "Unknown W890 motherboard load-line editor");

    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &row = rows[i];
        std::string first = text(edits.at(row.editor));
        std::string value = first;
        if (second && second->has(row.editor)) {
            check(!first.empty(), "A skipped load-line editor has no second text observation");
            value = text(second->at(row.editor));
        }
        if (overrides && overrides->count(row.editor)) first = value = overrides->at(row.editor);
        result.panelTextEdits.emplace_back(row.editor, row.caption, value);
        if (first.empty()) continue;
        const unsigned level = editLevel(value);
        const auto requested = std::to_string(level);
        const std::string key(row.key), route = target(row, alternate);
        if (value != first)
            result.fields.emplace_back(key + "_first_edit", std::string(row.caption) + " first edit text", first, first);
        result.fields.emplace_back(row.editor, std::string(row.caption) + " requested level", value, requested);
        if (i == 0 && !gnr) {
            result.fields.emplace_back("vcore_requested_slope", "VCore LL requested slope", requested, a0Slopes[level - 1]);
            result.fields.emplace_back("vcore_cd_write", route + " / normalized CD code",
                                       requested, std::to_string(a0CdCodes[level - 1]));
        } else {
            const auto *words = i == 0 ? gnrWords : row.page == 1 ? page1Words : page0Words;
            result.fields.emplace_back(key + "_word28_write", route + " / normalized word 0x28",
                                       requested, std::to_string(words[level - 1]));
        }
    }
    result.fields.emplace_back("pushButton_2", "Write", "QMessageBox::information", "Applied!");
}
}

void decodeR7W890C(const Json &inputs, BoardPanelResult &result, const Edits *overrides) {
    const bool apply = result.action == "board-loadline-apply";
    check(result.board == "w890" && result.pciVendor == 0x8086 && (apply || result.action == "board-loadline-refresh"),
          "Expected the W890 motherboard load-line action and Intel identity");
    keys(inputs, {"source_build", "controller_gnr", "b4_probe_status", "prior_labels", "readbacks",
                  "edits", "second_edits", "before_final_ocp_return", "after_qt_setters"});
    const auto &source = text(inputs.at("source_build"));
    check(source == "linux-1506" || source == "windows-1506", "Unknown W890 motherboard load-line source build");
    const auto &flag = inputs.at("controller_gnr");
    check(flag.kind == Json::Boolean, "Expected the captured W890 reader GNR flag");
    const bool gnr = flag.text == "true";
    const bool alternate = (uint(inputs.at("b4_probe_status"), 255) & 31u) == 0;
    check(apply || (!overrides && !inputs.has("edits") && !inputs.has("second_edits")),
          "W890 motherboard load-line edits require Apply");
    const bool cutOcp = inputs.has("before_final_ocp_return");
    const bool cutSetters = inputs.has("after_qt_setters");
    check(!cutOcp || (!cutSetters && capture_json::equals(inputs.at("before_final_ocp_return"), Json::Boolean, "true")),
          "Expected one load-line observation boundary");
    const unsigned setters = cutOcp ? 0u : cutSetters ? uint(inputs.at("after_qt_setters"), 18) : 19u;
    const auto &prior = inputs.at("prior_labels"), &readbacks = inputs.at("readbacks");
    keys(prior, {"label_24", "label_25", "label_44", "label_45"});
    keys(readbacks, {"vcore", "fivra", "faon", "ehv"});

    result.panel = "w890_mb";
    if (apply) applyRows(inputs, gnr, alternate, overrides, result);
    std::array<Reading, 4> reads;
    std::string staged;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &row = rows[i];
        reads[i] = readRow(readbacks.at(row.key), row, i == 0, gnr, alternate, result);
        if (i) staged += ' ';
        staged += std::to_string(reads[i].level);
    }
    result.fields.emplace_back("staged_levels", "Load-line levels returned in getter order", staged, staged);
    unsigned published = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &row = rows[i];
        const auto &old = text(prior.at(row.label));
        const bool visible = setters >= row.setter;
        if (visible) ++published;
        result.fields.emplace_back(row.label, row.caption, visible ? std::to_string(reads[i].primary) : "",
                                   visible ? std::to_string(reads[i].level) : old);
    }
    const std::string boundary = cutOcp ? "before-final-OCP-return" : cutSetters ? "before-next-setter" : "returned";
    result.fields.emplace_back("qt_setters", "Qt label setters observed", std::to_string(setters), std::to_string(setters));
    result.fields.emplace_back("outcome", "Refresh boundary", boundary, boundary);
    result.detail = "W890 motherboard refresh published " + std::to_string(published) + " of 4 load-line labels.";
}
} }
