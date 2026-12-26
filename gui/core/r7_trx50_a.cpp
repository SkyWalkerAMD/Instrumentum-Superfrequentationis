// SPDX-License-Identifier: GPL-2.0-only
#include "r7_trx50_a.h"
#include "board_panel.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include "r5_trx50_a.h"
#include <algorithm>
#include <array>
#include <initializer_list>
#include <limits>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Edits = std::map<std::string, std::string>;

const std::array<const char *, 5> labels{{"label_9", "label_10", "label_14", "label_42", "label_47"}};
const std::array<const char *, 5> captions{{"VSOC", "VDDIO", "MC Volt", "Soc Offset", "Misc Offset"}};

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected a TR5 rail capture object");
    for (const auto &item : object.members)
        check(std::find(allowed.begin(), allowed.end(), item.first) != allowed.end(), "Unknown TR5 rail field");
}

const std::string &text(const Json &value) {
    check(value.kind == Json::String, "Expected TR5 rail text");
    return value.text;
}

bool flag(const Json &value) {
    check(value.kind == Json::Boolean, "Expected a TR5 probe flag");
    return value.text == "true";
}

int capturedWord(const Json &source, const char *name) {
    if (!source.has(name) || source.at(name).kind == Json::Null) return -1;
    return static_cast<int>(capture_json::uint(source.at(name), 65535));
}

int parentMv(const Json &source, const char *name) {
    Json number = source.at(name);
    check(number.kind == Json::Number && !number.text.empty(), "Expected a parent rail result in mV");
    const bool negative = number.text.front() == '-';
    if (negative) number.text.erase(0, 1);
    const auto magnitude = capture_json::uint(number, negative ? 0x80000000u : 0x7fffffffu);
    return static_cast<int>(negative ? -static_cast<std::int64_t>(magnitude) : static_cast<std::int64_t>(magnitude));
}

int scaledWord(int word) { return word * 125 / 32; }

int offsetMv(int word) {
    // Both offset getters use one's complement. The all-ones word is another encoding of zero.
    return word < 0x8000 ? scaledWord(word) : -scaledWord(0xffff - word);
}

struct StandaloneRails {
    BoardPanelResult &out;
    std::string backend;
    std::string pending;
    int soc, offset, mc;
    unsigned page = 0, count = 0;

    StandaloneRails(BoardPanelResult &result, const char *route, const std::string &stop, const Json &words)
        : out(result), backend(route), pending(stop), soc(capturedWord(words, "soc_word")),
          offset(capturedWord(words, "soc_offset_word")), mc(capturedWord(words, "mc_word")) {}

    void event(const std::string &phase, const char *operation, int value, unsigned id) {
        std::string raw = backend + " page=" + std::to_string(page);
        if (backend == "SmbusExecute")
            raw += " id=" + std::to_string(id) + " bytes=" + (id == 5 ? "1" : "2");
        out.fields.emplace_back("rail_amd_" + std::to_string(count++), phase + " " + operation,
                                raw, std::to_string(value));
    }

    void select(const char *phase, unsigned next) {
        event(phase, "select", static_cast<int>(next), 5);
        page = next;
    }

    void apply(unsigned target, const std::string &value) {
        if (value.empty()) return;
        check(value.size() <= BoardPanelCaptureMaxBytes && value.find_first_not_of("0123456789") == std::string::npos,
              "Expected a normal decimal TR5 rail edit in mV");
        const auto mv = boardQtEditNumber(value, false);
        check(mv >= 800 && mv <= 1500, "TR5 rail capture edit range is 800 to 1500 mV");
        const int word = static_cast<int>(mv * 32 / 125);
        select("apply", target);
        event("apply", "write-voltage", word, 7);
        (target == 0 ? soc : mc) = word;
    }

    bool read(unsigned target, const char *name, const char *operation, int word) {
        select("refresh", target);
        if (pending == name) return false;
        check(word >= 0, "Missing completed TR5 standalone rail reply");
        event("refresh", operation, word, 6);
        return true;
    }
};

void applyEdits(const Json &edits, const Edits *overrides, StandaloneRails &rails) {
    const std::array<const char *, 2> names{{"lineEdit_2", "lineEdit_7"}};
    keys(edits, {"lineEdit_2", "lineEdit_7"});
    if (overrides)
        for (const auto &entry : *overrides)
            check(entry.first == names[0] || entry.first == names[1], "Unknown standalone TR5 voltage editor");
    for (unsigned i = 0; i < names.size(); ++i) {
        const char *name = names[i];
        auto value = edits.has(name) ? text(edits.at(name)) : std::string();
        if (overrides && overrides->count(name)) value = overrides->at(name);
        rails.out.panelTextEdits.emplace_back(name, i == 0 ? "VSOC (mV)" : "MC Volt (mV)", value);
        rails.apply(i, value);
    }
    rails.out.fields.emplace_back("rail_notice", "Write", "QMessageBox", "Applied!");
}

void clockFields(const Json &clocks, bool clk0Visible, BoardPanelResult &out) {
    check(clocks.kind == Json::Array && clocks.items.size() == 2, "Expected captured CLK1 and CLK0");
    for (unsigned i = 0; i < clocks.items.size(); ++i) {
        const auto &clock = clocks.items[i];
        check(clock.kind == Json::Number, "Expected a numeric TR5 clock in MHz");
        const double mhz = boardQtToDouble(clock.text);
        check(std::isfinite(mhz), "Expected a finite TR5 clock in MHz");
        out.fields.emplace_back(i == 0 ? "d1_5" : "d1_6", i == 0 ? "CLK1" : "CLK0",
                                clock.text, boardQtNumber(mhz), i == 0 || clk0Visible);
    }
}

int thirdReply(const Json &data) {
    check(data.kind == Json::Array && data.items.size() == 4, "Expected a four-byte VDDIO capture");
    std::array<unsigned, 4> bytes;
    for (unsigned i = 0; i < bytes.size(); ++i) bytes[i] = capture_json::uint(data.items[i], 255);
    return static_cast<int>(bytes[2] | (bytes[3] << 8));
}

void thirdReadbacks(BoardPanelResult &out, int word, int offset) {
    check(word >= 0 && offset >= 0, "Missing completed TR5 third-controller reply");
    const std::array<const char *, 6> ops{{"select", "request", "read-voltage", "clear", "select", "read-offset"}};
    const std::array<std::string, 6> values{{"0", "", std::to_string(word), "", "1", std::to_string(offset)}};
    for (unsigned i = 0; i < ops.size(); ++i)
        out.fields.emplace_back("rail_third_" + std::to_string(i), ops[i], "third controller", values[i]);
}

void previousLabels(const Json *prior, BoardPanelResult &out) {
    for (unsigned i = 0; i < labels.size(); ++i) {
        const char *name = labels[i];
        out.fields.emplace_back(name, captions[i], "",
            prior && prior->has(name) ? text(prior->at(name)) : "Previous value not captured");
    }
}
}

void decodeR7Trx50A(const Json &in, BoardPanelResult &out, const Edits *overrides) {
    const bool apply = out.action == "fallback-rail-apply";
    check(apply || out.action == "fallback-rail-refresh", "Unknown TR5 rail action");
    keys(in, {"source", "tr5_bdf", "shimada", "probe_6c", "probe_d2", "backend_selector", "clock_readbacks",
              "standalone", "third", "parents_mv", "pending_read", "prior_display", "edits"});
    check(capture_json::equals(in.at("source"), Json::String, "linux"), "TR5 rail capture requires the Linux fallback");
    (void)flag(in.at("shimada"));
    checkTr5FallbackRoute(in, out, false);
    const bool present = flag(in.at("probe_6c"));
    const auto selector = in.has("backend_selector")
        ? capture_json::uint(in.at("backend_selector"), std::numeric_limits<std::uint32_t>::max()) : 0u;
    // The ordinary and engineering-sample constructors both initialize +0x58 to zero.
    // Select SmbusExecute only when the capture supplies the observed conditional value.
    const char *backend = selector == 1 ? "SmbusExecute" : "register";
    const auto stop = in.has("pending_read") ? text(in.at("pending_read")) : std::string();
    check(!in.has("pending_read") || stop == "mc" || (present && (stop == "vsoc" || stop == "soc_offset")),
          "Unknown or unreachable pending TR5 rail read");
    const Json &words = in.at("standalone");
    if (present) keys(words, {"soc_word", "soc_offset_word", "mc_word"});
    else keys(words, {"mc_word"});
    check(present ? !in.has("parents_mv") : !in.has("third"), "TR5 rail source disagrees with the captured probe");
    int vddio = -1, misc = -1;
    if (in.has("third")) {
        const auto &third = in.at("third");
        keys(third, {"vddio_cd", "misc_offset_word"});
        if (third.has("vddio_cd") && third.at("vddio_cd").kind != Json::Null)
            vddio = thirdReply(third.at("vddio_cd"));
        misc = capturedWord(third, "misc_offset_word");
    }
    if (in.has("parents_mv")) {
        const auto &parents = in.at("parents_mv");
        keys(parents, {"vsoc", "soc_offset", "vddio", "misc_offset"});
        for (const auto &sample : parents.members)
            if (sample.second.kind != Json::Null) (void)parentMv(parents, sample.first.c_str());
    }
    const Json *prior = in.has("prior_display") ? &in.at("prior_display") : nullptr;
    if (prior) {
        keys(*prior, {"label_9", "label_10", "label_14", "label_42", "label_47"});
        for (const auto &entry : prior->members) (void)text(entry.second);
    }
    check(apply ? present : (!in.has("edits") && !overrides), "Only the present-controller rail Apply accepts edits");
    out.panel = "tr5_mb";
    out.fields.emplace_back("label_15", "Voltage unit", "mV", "MV");
    out.fields.emplace_back("rail_backend", in.has("backend_selector") ? "Standalone AMD backend (captured selector)" :
                            "Standalone AMD backend (constructor default)", std::to_string(selector), backend);
    out.fields.emplace_back("rail_soc_source", "VSOC and Soc Offset source", present ? "1" : "0",
                            present ? "Standalone page 0" : "First parent, second rail");
    out.fields.emplace_back("rail_vddio_source", "VDDIO and Misc Offset source", present ? "1" : "0",
                            present ? "Third controller" : "Second parent, second rail");
    StandaloneRails rails(out, backend, stop, words);
    if (apply) applyEdits(in.at("edits"), overrides, rails);
    out.fields.emplace_back("rail_refresh", "TR5 panel", "refresh", "Refresh");
    clockFields(in.at("clock_readbacks"), !in.has("probe_d2") || flag(in.at("probe_d2")), out);

    int soc = 0, offset = 0;
    bool ready = true;
    if (present) {
        ready = rails.read(0, "vsoc", "read-voltage", rails.soc) &&
                rails.read(0, "soc_offset", "read-offset", rails.offset);
        soc = rails.soc;
        offset = rails.offset;
    } else {
        soc = parentMv(in.at("parents_mv"), "vsoc");
        offset = parentMv(in.at("parents_mv"), "soc_offset");
    }
    if (ready) ready = rails.read(1, "mc", "read-voltage", rails.mc);
    if (ready) {
        if (present) thirdReadbacks(out, vddio, misc);
        else {
            vddio = parentMv(in.at("parents_mv"), "vddio");
            misc = parentMv(in.at("parents_mv"), "misc_offset");
        }
        const int socMv = present ? scaledWord(soc) : soc;
        const int socOffset = present ? offsetMv(offset) : offset;
        const int code = vddio & 0xfff;
        const int vddioMv = present ? (code == 0 ? 0 : (code + 49) * 5) : vddio;
        const bool showVoltage = (socMv >= 751 && socMv <= 2299) || socOffset == 0;
        const std::array<int, 5> raw{{soc, vddio, rails.mc, offset, misc}};
        const std::array<int, 5> mv{{showVoltage ? socMv : 0, vddioMv, scaledWord(rails.mc),
                                     showVoltage ? 0 : socOffset, present ? offsetMv(misc) : misc}};
        for (unsigned i = 0; i < labels.size(); ++i)
            out.fields.emplace_back(labels[i], captions[i], std::to_string(raw[i]), std::to_string(mv[i]));
    } else {
        previousLabels(prior, out);
    }
    out.detail = ready ? "returned" : "pending " + stop;
    out.fields.emplace_back("rail_status", "Rail capture status", stop, out.detail);
}
} }
