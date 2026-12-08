// SPDX-License-Identifier: GPL-2.0-only
#include "r7_trx50_c.h"
#include "board_panel.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include "r5_trx50_a.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <set>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using Edits = std::map<std::string, std::string>;

struct Row {
    const char *edit, *label, *caption, *without6c, *with6c;
    bool ocp;
};

const std::array<Row, 8> rows{{
    {"lineEdit_8",  "label_20", "VCore0 LL",  "local-A.ll1",     "local-A.ll1",    false},
    {"lineEdit_9",  "label_21", "VSOC LL",    "local-A.ll2",     "auxiliary.ll2",  false},
    {"lineEdit_10", "label_22", "VCore OCP",  "primary.ocp1",   "primary.ocp1",   true},
    {"lineEdit_11", "label_23", "VSOC OCP",   "primary.ocp2",   "auxiliary.ocp2", true},
    {"lineEdit_13", "label_27", "VCore1 LL",  "local-B.ll1",     "local-B.ll1",    false},
    {"lineEdit_14", "label_30", "VCore1 OCP", "secondary.ocp1", "secondary.ocp1", true},
    {"lineEdit_15", "label_32", "VDDIO LL",   "local-B.ll2",     "third.ll",       false},
    {"lineEdit_18", "label_37", "VDDIO OCP",  "secondary.ocp2", "third.ocp1",     true}
}};

struct UpperLabel { const char *control, *caption, *sample; };
// These first-section values are captured at the setter boundary, after any rail conversion.
// The last two offsets also retain the identity of the getter selected by the original.
const UpperLabel upper[] = {
    {"label_8","Vcore0","vcore0"}, {"label_9","VSOC","vsoc"}, {"label_10","VDDIO","vddio"},
    {"label_11","1.8VPLL","pll"}, {"label_12","Vcore1","vcore1"}, {"label_14","MC Volt","mc"},
    {"label_25","C1V0","c1v0"}, {"label_35","TMC",nullptr},
    {"label_40","Core0 Offset","core0_offset"}, {"label_42","Soc Offset","soc_offset"}
};

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected a TR5 feedback object");
    for (const auto &entry : object.members)
        check(std::find(allowed.begin(), allowed.end(), entry.first) != allowed.end(),
              "Unknown TR5 feedback capture member");
}

bool flag(const Json &value) {
    check(value.kind == Json::Boolean, "Expected a Boolean TR5 capture flag");
    return value.text == "true";
}

const std::string &text(const Json &value) {
    check(value.kind == Json::String, "Expected TR5 control text");
    return value.text;
}

std::int64_t integer(const Json &value) {
    check(value.kind == Json::Number && !value.text.empty(), "Expected a signed TR5 sample");
    if (value.text.front() != '-') return uint(value, 0x7fffffffu);
    Json magnitude = value;
    magnitude.text.erase(0, 1);
    return -static_cast<std::int64_t>(uint(magnitude, 0x80000000u));
}

bool fallback(const Json &in, const BoardPanelResult &out) {
    const auto &source = text(in.at("source"));
    const bool windows = source == "windows";
    check(windows || source == "linux", "Expected Linux or Windows TR5 feedback");
    if (windows) {
        check(!in.has("tr5_bdf") && !in.has("shimada"), "Unexpected Linux TR5 route in Windows capture");
        if (in.has("root_device_id")) (void)uint(in.at("root_device_id"), 65535);
        if (in.has("tr5_menu_flag")) {
            const auto &menu = in.at("tr5_menu_flag");
            if (menu.kind == Json::String) (void)capture_json::word(menu);
            else if (menu.kind != Json::Boolean) (void)uint(menu, 0xffffffffu);
        }
    } else {
        check(!in.has("root_device_id") && !in.has("tr5_menu_flag"), "Unexpected Windows TR5 route in Linux capture");
        if (in.has("shimada")) (void)flag(in.at("shimada"));
    }
    checkTr5FallbackRoute(in, out, windows);
    return windows;
}

// The comparison covers ordinary base-10 operands. LL levels and OCP words
// here describe the owned mock's input domain, not physical acceptance.
unsigned operand(const std::string &value, bool ocp) {
    auto begin = skipBoardQtSpace(value, 0);
    if (begin < value.size() && value[begin] == '+') ++begin;
    auto end = begin;
    while (end < value.size() && value[end] >= '0' && value[end] <= '9') ++end;
    check(begin != end && skipBoardQtSpace(value, end) == value.size(), "Expected an ordinary decimal TR5 operand");
    Json digits;
    digits.kind = Json::Number;
    digits.text = value.substr(begin, end - begin);
    const unsigned n = uint(digits, ocp ? 65535u : 8u);
    check(ocp || n != 0, "Expected a TR5 load-line level from 1 to 8");
    return n;
}

void setEdit(Edits &edits, const std::string &name, const std::string &value) {
    auto it = edits.find(name);
    check(it != edits.end() && value.size() <= BoardPanelCaptureMaxBytes, "Unknown or oversized TR5 feedback edit");
    it->second = value;
}

Edits readEdits(const Json &in, const Edits *overrides) {
    Edits edits;
    for (const auto &row : rows) edits.emplace(row.edit, "");
    if (in.has("edits")) {
        const auto &recorded = in.at("edits");
        check(recorded.kind == Json::Object, "Expected the eight original TR5 edit names");
        for (const auto &entry : recorded.members) setEdit(edits, entry.first, text(entry.second));
    }
    if (overrides) for (const auto &entry : *overrides) setEdit(edits, entry.first, entry.second);
    return edits;
}

using Samples = std::map<std::string, std::int64_t>;
Samples readSamples(const Json &in) {
    Samples samples;
    if (!in.has("readbacks")) return samples;
    const auto &source = in.at("readbacks");
    keys(source, {"local-A.ll1","local-A.ll2","local-B.ll1","local-B.ll2","primary.ocp1","primary.ocp2",
                  "secondary.ocp1","secondary.ocp2","secondary.ll2","auxiliary.ll2","auxiliary.ocp2","third.ll","third.ocp1"});
    for (const auto &entry : source.members) samples.emplace(entry.first, integer(entry.second));
    return samples;
}

struct RefreshReplies {
    std::array<std::pair<std::string,std::string>,2> clocks;
    Samples upperMv;
    int enable = -1;

    explicit RefreshReplies(const Json &in) {
        if (in.has("clock_readbacks")) {
            const auto &list = in.at("clock_readbacks");
            check(list.kind == Json::Array && list.items.size() == clocks.size(), "Expected CLK1 and CLK0 getter replies");
            for (std::size_t i = 0; i < clocks.size(); ++i) {
                const auto &reply = list.items[i];
                check(reply.kind == Json::Number, "Expected a decimal clock reply");
                const double value = boardQtToDouble(reply.text);
                check(std::isfinite(value) && value >= 0, "Expected a finite nonnegative clock reply");
                clocks[i] = {reply.text, boardQtNumber(value)};
            }
        }
        if (in.has("upper_display_mv")) {
            const auto &mv = in.at("upper_display_mv");
            keys(mv, {"vcore0","vsoc","vddio","pll","vcore1","mc","c1v0","core0_offset","soc_offset",
                      "secondary_offset2","third_offset2","secondary_offset"});
            for (const auto &entry : mv.members) upperMv.emplace(entry.first, integer(entry.second));
        }
        if (in.has("enable_byte")) enable = static_cast<int>(uint(in.at("enable_byte"), 255));
    }
    std::string upperText(const char *key) const {
        const auto pos = upperMv.find(key);
        check(pos != upperMv.end(), "Missing completed first-section TR5 label value");
        return std::to_string(pos->second);
    }
};

std::set<std::string> acceptedOcp(const Json &in) {
    std::set<std::string> accepted;
    if (!in.has("mock_accepts_ocp")) return accepted;
    const auto &list = in.at("mock_accepts_ocp");
    check(list.kind == Json::Array && list.items.size() <= 4, "Expected a subset of the four TR5 OCP edits");
    for (const auto &value : list.items) {
        const auto &name = text(value);
        const auto it = std::find_if(rows.begin(), rows.end(), [&](const Row &r) { return name == r.edit && r.ocp; });
        check(it != rows.end() && accepted.insert(name).second, "Unknown or duplicate TR5 OCP response");
    }
    return accepted;
}

// Keep setter events in original order and expose each widget's final or
// retained text once. The Windows refresh can set the same QLabel twice.
class Screen {
    BoardPanelResult &out;
    std::vector<BoardPanelField> state;
    unsigned nextPublication = 0;

    BoardPanelField &find(const std::string &name) {
        const auto it = std::find_if(state.begin(), state.end(), [&](const BoardPanelField &f) { return f.control == name; });
        check(it != state.end(), "Unknown previous TR5 display");
        return *it;
    }
    void add(const char *name, const char *caption, bool visible = true) {
        state.emplace_back(name, caption, "", "Previous value not captured", visible);
    }
public:
    Screen(BoardPanelResult &result, const Json &in, bool d2, bool windows) : out(result) {
        out.fields.emplace_back("label_44", "CLK1 caption", "retranslateUi", "CLK1");
        out.fields.emplace_back("label_45", "CLK0 caption", "retranslateUi", "CLK0", d2);
        add("d1_5","CLK1");
        add("d1_6","CLK0",d2);
        for (const auto &label : upper) add(label.control, label.caption);
        add("label_47","Misc Offset");
        state.emplace_back("label_48","Core1 Offset value cell","retranslateUi","TMC");
        if (windows) state.emplace_back("label_49","Core1 Offset caption","retranslateUi","Core1 Offset");
        else add("label_49","Core1 Offset caption");
        for (const auto &row : rows) add(row.label, row.caption);
        add("checkBox","Enable");
        if (in.has("prior_display")) {
            const auto &prior = in.at("prior_display");
            check(prior.kind == Json::Object, "Expected previous TR5 display values");
            for (const auto &entry : prior.members) {
                auto &field = find(entry.first);
                field.raw = "previous";
                field.display = entry.first == "checkBox" ? (flag(entry.second) ? "true" : "false") : text(entry.second);
            }
        }
    }
    void publish(const char *name, const std::string &source, const std::string &value) {
        auto &field = find(name);
        field.raw = source;
        field.display = value;
        out.fields.emplace_back("publication_" + std::to_string(nextPublication++), field.label, name, value);
    }
    void finish() { out.fields.insert(out.fields.end(), state.begin(), state.end()); }
};

struct Feedback {
    BoardPanelResult &out;
    bool windows, sixc;
    int requestStatus;
    const std::string &stop;
    Samples &samples;
    Screen &screen;

    const char *receiver(std::size_t i, bool read) const {
        // legacy_quirk tr5_fallback_vddio_ll_readback_object_differs_by_os
        if (read && i == 6 && !sixc && !windows) return "secondary.ll2";
        return sixc ? rows[i].with6c : rows[i].without6c;
    }
    void selectors(const std::string &phase) {
        // legacy_quirk tr5_fallback_pe_local_ll_addresses_follow_6c
        const bool alternate = windows && sixc;
        out.fields.emplace_back(phase + "_local_A", "Local controller A selector", "local-A", alternate ? "0xac" : "0x88");
        out.fields.emplace_back(phase + "_local_B", "Local controller B selector", "local-B", alternate ? "0xb0" : "0xa0");
    }
    bool apply(const Edits &edits, const std::set<std::string> &accepted) {
        selectors("apply");
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto &row = rows[i];
            const std::string id = row.edit;
            const auto &gate = edits.at(id);
            out.fields.emplace_back("gate_" + id, row.caption, id, gate.empty() ? "Empty" : "Populated");
            if (gate.empty()) continue;
            // legacy_quirk tr5_fallback_ll2_reads_other_edit
            const char *from = (i == 6 && !sixc) ? rows[4].edit : row.edit;
            const unsigned n = operand(edits.at(from), row.ocp);
            const auto display = std::to_string(n);
            out.fields.emplace_back("convert_" + id, row.caption, from, display);
            if (i == 5 && stop == "before-request:lineEdit_14") return false;
            const char *source = receiver(i, false);
            out.fields.emplace_back("request_" + id, row.caption, source, display);
            if (accepted.count(id)) samples[source] = n;
            if (requestStatus >= 0)
                out.fields.emplace_back("return_" + id, "Mock request return", source, std::to_string(requestStatus));
            if (windows && (i == 2 || i == 5)) {
                const char *parent = i == 2 ? "primary" : "secondary";
                out.fields.emplace_back("followup_" + id, "Parent follow-up", parent, "0x781");
                out.fields.emplace_back("child_a8_" + id, "First child callback", parent, "+0xa8");
                out.fields.emplace_back("child_b0_" + id, "Second child callback", parent, "+0xb0");
                if (requestStatus >= 0)
                    out.fields.emplace_back("return_parent_" + id, "Mock parent return", parent, std::to_string(requestStatus));
            }
        }
        out.fields.emplace_back("messageBox", "Write", "pushButton_2", "Applied!");
        return stop != "modal-open";
    }
    void refresh(const RefreshReplies &replies, bool afterModal) {
        out.fields.emplace_back("refresh", "tr5_mb::refresh", afterModal ? "after-modal" : "explicit", "Called");
        for (std::size_t i = 0; i < replies.clocks.size(); ++i) {
            const auto &clock = replies.clocks[i];
            check(!clock.first.empty(), "Missing completed TR5 clock reply");
            screen.publish(i == 0 ? "d1_5" : "d1_6", clock.first, clock.second);
        }
        selectors("refresh");
        const std::size_t readOrder[] = {0,1,3,6,7,2,4,5};
        for (const auto i : readOrder) {
            if (i == 5 && stop == "before-read:secondary.ocp1") return;
            const char *source = receiver(i, true);
            const auto it = samples.find(source);
            check(it != samples.end(), "Missing completed TR5 load-line or OCP getter");
            out.fields.emplace_back("read_" + std::string(rows[i].label), rows[i].caption, source, std::to_string(it->second));
        }
        for (const auto &label : upper) {
            if (label.sample) screen.publish(label.control, label.sample, replies.upperText(label.sample));
            else screen.publish(label.control, "constant", "2400");
        }
        const char *misc = sixc ? "third_offset2" : "secondary_offset2";
        screen.publish("label_47", misc, replies.upperText(misc));
        // legacy_quirk tr5_fallback_pe_last_offset_overwrites_label_47
        // The ELF sets the adjacent Core1 Offset caption (label_49).
        screen.publish(windows ? "label_47" : "label_49", "secondary_offset", replies.upperText("secondary_offset"));
        const std::size_t publishOrder[] = {0,1,2,5,6,3,4,7};
        for (const auto i : publishOrder) {
            if (i == 3 && stop == "before-publish:label_23") return;
            const char *source = receiver(i, true);
            screen.publish(rows[i].label, source, std::to_string(samples.at(source)));
        }
        if (stop == "before-enable") return;
        check(replies.enable >= 0, "Missing completed TR5 Enable byte");
        out.firstEnableReadback = (replies.enable >> 3) & 1;
        screen.publish("checkBox", std::to_string(replies.enable), out.firstEnableReadback ? "true" : "false");
    }
};
}

void decodeR7Trx50C(const Json &in, BoardPanelResult &out, const Edits *overrides) {
    keys(in, {"source","root_device_id","tr5_menu_flag","tr5_bdf","shimada","probe_6c","responds_at_d2",
              "edits","readbacks","mock_accepts_ocp","mock_return_status","clock_readbacks","upper_display_mv",
              "enable_byte","prior_display","checkpoint"});
    const bool apply = out.action == "fallback-vrm-feedback";
    check(apply || out.action == "fallback-vrm-refresh", "Unknown TR5 VRM feedback action");
    check(apply || (!overrides && !in.has("mock_accepts_ocp") && !in.has("mock_return_status")),
          "Explicit TR5 VRM refresh only consumes readbacks");
    const bool windows = fallback(in, out);
    const bool sixc = flag(in.at("probe_6c")), d2 = flag(in.at("responds_at_d2"));
    const auto edits = readEdits(in, overrides);
    const std::string stop = in.has("checkpoint") ? text(in.at("checkpoint")) : "";
    if (in.has("checkpoint"))
        check((apply && (stop == "modal-open" || (stop == "before-request:lineEdit_14" && !edits.at("lineEdit_14").empty()))) ||
              stop == "before-read:secondary.ocp1" || stop == "before-publish:label_23" || stop == "before-enable",
              "Unknown or unreachable TR5 VRM checkpoint");
    auto samples = readSamples(in);
    const auto accepted = acceptedOcp(in);
    const RefreshReplies replies(in);
    const int status = in.has("mock_return_status") ? static_cast<int>(uint(in.at("mock_return_status"),1)) : -1;
    out.panel = "tr5_mb";
    for (const auto &row : rows) {
        if (apply) out.panelTextEdits.emplace_back(row.edit, row.caption, edits.at(row.edit));
        else out.fields.emplace_back(row.edit, row.caption, "retained", edits.at(row.edit));
    }
    Screen screen(out, in, d2, windows);
    Feedback operation{out, windows, sixc, status, stop, samples, screen};
    if (!apply || operation.apply(edits, accepted)) operation.refresh(replies, apply);
    screen.finish();
    out.detail = stop.empty() ? "returned" : "observed " + stop;
}
} }
