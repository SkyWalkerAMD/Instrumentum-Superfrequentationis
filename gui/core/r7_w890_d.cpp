// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w890_d.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using Edits = std::map<std::string, std::string>;

struct Rail {
    const char *edit, *label, *caption, *windowsCaption, *parent, *request, *read;
    unsigned maximumMv;
    const char *captionFor(bool windows) const { return windows && windowsCaption ? windowsCaption : caption; }
};

// w890_mb::on_pushButton_clicked (ELF 0xa3ed30, PE 0xd66010).
// legacy_quirk w890_board_primary_faon_caption_depends_on_edition
const std::array<Rail, 6> rails{{
    {"lineEdit",   "label_8",  "VCore_1.8V_In", nullptr,         "0x30", "wr_vcore",  "rd_vcore",  2800},
    {"lineEdit_2", "label_9",  "FIVRA_1.8V_In", nullptr,         "0x38", "wr_vcore2", "rd_vcore2", 2800},
    {"lineEdit_3", "label_10", "FAON_1.0v_In",  "FAON_0.77v_In", "0x38", "wr_vcore",  "rd_vcore",  1800},
    {"lineEdit_4", "label_11", "EHV_1.8v_In",   nullptr,         "0x40", "wr_vcore",  "rd_vcore",  2800},
    {"lineEdit_5", "label_12", "MC_VCCD0",      nullptr,         "0x48", "wr_vcore",  "rd_vcore",  1800},
    {"lineEdit_9", "label_18", "MC_VCCD1",      nullptr,         "0x48", "wr_vcore2", "rd_vcore2", 1800}
}};

const std::string &text(const Json &value) {
    check(value.kind == Json::String, "Expected W890 voltage capture text");
    return value.text;
}

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected a W890 voltage capture object");
    for (const auto &member : object.members)
        check(std::find(allowed.begin(), allowed.end(), member.first) != allowed.end(),
              "Unknown W890 voltage capture member");
}

struct Boundary {
    std::size_t editors = rails.size(), getterEntries = 14, getterReturns = 14, setters = 19;
    bool notice = true, refresh = true;
    std::string id = "returned", description = "Apply and refresh returned";
};

Boundary boundary(const Json &in) {
    Boundary b;
    unsigned stops = 0;
    for (const char *key : {"at_request", "dialog_open", "before_getter_return", "after_qt_setters"})
        if (in.has(key)) ++stops;
    check(stops <= 1, "Expected one W890 Apply observation boundary");
    if (in.has("at_request") || in.has("dialog_open")) {
        b.refresh = false;
        b.getterEntries = b.getterReturns = b.setters = 0;
        if (in.has("at_request")) {
            const auto &name = text(in.at("at_request"));
            const auto it = std::find_if(rails.begin(), rails.end(), [&](const Rail &r) { return name == r.edit; });
            check(it != rails.end(), "Unknown W890 voltage request boundary");
            const auto row = static_cast<std::size_t>(it - rails.begin());
            b.editors = row + 1;
            b.notice = false;
            b.id = "request-" + std::to_string(row);
            b.description = "At voltage request from " + name;
        } else {
            check(capture_json::equals(in.at("dialog_open"), Json::Boolean, "true"), "Expected an open Write dialog");
            b.id = "notice";
            b.description = "Write dialog open";
        }
    } else if (in.has("before_getter_return")) {
        b.getterEntries = uint(in.at("before_getter_return"), 14);
        check(b.getterEntries != 0, "W890 typed getter ordinals run from 1 through 14");
        b.getterReturns = b.getterEntries - 1;
        b.setters = 0;
        b.id = "getter-" + std::to_string(b.getterReturns);
        b.description = "Before typed getter " + std::to_string(b.getterEntries) + " returned";
    } else if (in.has("after_qt_setters")) {
        b.setters = uint(in.at("after_qt_setters"), 6);
        b.id = "setter-" + std::to_string(b.setters);
        b.description = "After " + std::to_string(b.setters) + " voltage label setters";
    }
    return b;
}

struct RowValues {
    std::string first, second, prior, readback;
};

std::array<RowValues, 6> readRows(const Json &in, const Boundary &b, const Edits *overrides) {
    const auto &edits = in.at("edits"), &prior = in.at("prior_labels"), &reads = in.at("readback_mv");
    const Json *second = in.has("second_edits") ? &in.at("second_edits") : nullptr;
    check(edits.kind == Json::Object && edits.members.size() == rails.size(), "Expected six W890 voltage editors");
    check(prior.kind == Json::Object && prior.members.size() == rails.size(), "Expected six prior W890 voltage labels");
    const std::size_t returnedVoltages = std::min(rails.size(), b.getterReturns);
    check(reads.kind == Json::Object && reads.members.size() == returnedVoltages,
          "Expected one millivolt observation per returned voltage getter");
    if (second) {
        check(second->kind == Json::Object, "Expected W890 second voltage editor observations");
        for (const auto &entry : second->members)
            check(edits.members.count(entry.first) != 0, "Unknown W890 second voltage editor");
    }
    if (overrides) {
        std::size_t remaining = BoardPanelCaptureMaxBytes;
        for (const auto &entry : *overrides) {
            check(edits.members.count(entry.first) != 0, "Unknown W890 voltage editor override");
            check(entry.second.size() <= remaining, "W890 voltage editor overrides exceed the capture limit");
            remaining -= entry.second.size();
        }
    }

    std::array<RowValues, 6> values;
    for (std::size_t i = 0; i < rails.size(); ++i) {
        const auto &rail = rails[i];
        auto &row = values[i];
        row.first = text(edits.at(rail.edit));
        row.second = row.first;
        if (second && second->has(rail.edit)) {
            check(i < b.editors && !row.first.empty(), "A skipped W890 voltage editor has no second observation");
            row.second = text(second->at(rail.edit));
        }
        if (overrides && overrides->count(rail.edit))
            row.first = row.second = overrides->at(rail.edit);
        if (!b.notice && i + 1 == b.editors)
            check(!row.first.empty(), "The captured W890 request boundary requires a nonempty editor");
        row.prior = text(prior.at(rail.label));
        if (i < returnedVoltages) {
            const unsigned mv = uint(reads.at(rail.label), static_cast<unsigned>(std::numeric_limits<std::int32_t>::max()));
            row.readback = std::to_string(mv);
        }
    }
    return values;
}

void countField(BoardPanelResult &r, const char *id, const char *label, std::size_t count) {
    const auto s = std::to_string(count);
    r.fields.emplace_back(id, label, s, s);
}
}

void decodeR7W890D(const Json &in, BoardPanelResult &r, const Edits *overrides) {
    check(r.board == "w890" && r.action == "board-voltage-apply" && r.pciVendor == 0x8086,
          "Expected W890 motherboard voltage Apply with Intel PCI identity");
    keys(in, {"source_build", "edits", "second_edits", "prior_labels", "readback_mv",
              "at_request", "dialog_open", "before_getter_return", "after_qt_setters"});
    const auto &build = text(in.at("source_build"));
    const bool windows = build == "windows-1506";
    check(windows || build == "linux-1506", "Unknown original W890 voltage panel edition");
    const auto b = boundary(in);
    const auto values = readRows(in, b, overrides);
    r.panel = "w890_mb";

    for (std::size_t i = 0; i < rails.size(); ++i) {
        const auto &rail = rails[i];
        const auto &v = values[i];
        const std::string caption = rail.captionFor(windows);
        r.panelTextEdits.emplace_back(rail.edit, caption, v.second);
        if (i >= b.editors || v.first.empty()) continue;
        if (v.first != v.second)
            r.fields.emplace_back(std::string(rail.edit) + "_first", caption + " first edit text", v.first, v.first);
        // legacy_quirk w890_board_primary_nonempty_parse_failure_reaches_zero_argument
        const auto parsed = static_cast<unsigned>(boardQtEditNumber(v.second, false));
        r.fields.emplace_back(std::string(rail.edit) + "_parsed", caption + " unsigned decimal input",
                              v.second, std::to_string(parsed));
        r.fields.emplace_back(rail.edit, caption + " request (mV) / " + rail.request + " / parent " + rail.parent,
                              v.second, std::to_string(std::min(parsed, rail.maximumMv)));
    }

    // legacy_quirk w890_board_primary_blank_apply_still_notifies_and_reads
    // The remaining five EC edit branches are blank in this capture format.
    if (b.notice) r.fields.emplace_back("pushButton", "Write", "QMessageBox::information", "Applied!");
    countField(r, "ec_reads", "EC byte reads before the typed getters", b.refresh ? 5u : 0u);
    countField(r, "typed_getter_entries", "Typed getters entered", b.getterEntries);
    countField(r, "typed_getter_returns", "Typed getters returned", b.getterReturns);
    for (std::size_t i = 0; i < std::min(rails.size(), b.getterReturns); ++i) {
        const auto &rail = rails[i];
        const std::string caption = rail.captionFor(windows);
        r.fields.emplace_back(std::string(rail.label) + "_readback",
                              caption + " readback (mV) / " + rail.read + " / parent " + rail.parent,
                              values[i].readback, values[i].readback);
    }
    for (std::size_t i = 0; i < rails.size(); ++i) {
        const auto &v = values[i];
        const bool published = i < b.setters;
        r.fields.emplace_back(rails[i].label, rails[i].captionFor(windows), published ? v.readback : "",
                              published ? v.readback : v.prior);
    }
    countField(r, "qt_setters", "Qt label setters completed", b.setters);
    r.fields.emplace_back("outcome", "Apply observation boundary", b.id, b.description);
    r.detail = "W890 motherboard Apply published " + std::to_string(std::min(b.setters, rails.size())) +
               " of 6 voltage labels.";
}
} }
