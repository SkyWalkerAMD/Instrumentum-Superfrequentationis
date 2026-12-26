// SPDX-License-Identifier: GPL-2.0-only
#include "r7_z790_b.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "r4_z790_a.h"
#include "r6_z790_b.h"

#include <algorithm>
#include <initializer_list>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Edits = std::map<std::string, std::string>;

void keys(const Json &obj, std::initializer_list<const char *> allowed) {
    check(obj.kind == Json::Object, "Expected a Z790 ring/Atom capture object");
    for (const auto &item : obj.members)
        check(std::find(allowed.begin(), allowed.end(), item.first) != allowed.end(),
              "Unknown Z790 ring/Atom capture member");
}

void number(BoardPanelResult &r, const char *control, const char *label, unsigned value) {
    const std::string text = std::to_string(value);
    r.fields.emplace_back(control, label, text, text);
}

void state(BoardPanelResult &r, const std::string &where, bool complete) {
    r.fields.emplace_back("capture_state", "Capture state", where, complete ? "complete" : "awaiting_capture");
    r.detail = complete ? where : "Awaiting captured " + where;
}

unsigned editorNumber(const std::string &text, unsigned minimum, unsigned maximum) {
    check(!text.empty() && text.size() <= 2 && text.find_first_not_of("0123456789") == std::string::npos,
          "Expected an ordinary decimal Z790 control value");
    const auto value = static_cast<unsigned>(boardQtEditNumber(text, false));
    check(value >= minimum && value <= maximum, "Z790 control value outside this capture's supported range");
    return value;
}

std::vector<unsigned> coreMasks(const Json &input) {
    std::vector<unsigned> masks;
    if (!input.has("core_masks")) return masks;
    const auto &values = input.at("core_masks");
    check(values.kind == Json::Array && values.items.size() <= 3, "Expected up to three captured Core masks");
    for (const auto &item : values.items) {
        const auto mask = capture_json::uint(item, UINT32_MAX);
        check(mask && !(mask & (mask - 1u)) && std::find(masks.begin(), masks.end(), mask) == masks.end(),
              "Expected distinct captured single-Core masks");
        masks.push_back(mask);
    }
    return masks;
}

void maskLookup(BoardPanelResult &r, const char *id, const char *label, unsigned ordinal,
                const std::vector<unsigned> &masks) {
    std::ostringstream mask;
    mask.imbue(std::locale::classic());
    mask << "0x" << std::hex << masks.at(ordinal);
    r.fields.emplace_back(id, label, std::to_string(ordinal), mask.str());
}

void apply(const Json &in, BoardPanelResult &r, bool windows, const Edits *edits) {
    keys(in, {"pci_device", "hedt_bdf", "source_build", "option", "ratio", "core_text", "core_masks", "ring_limits"});
    unsigned option = capture_json::uint(in.at("option"), 10);
    unsigned ratio = capture_json::uint(in.at("ratio"), 44);
    check(option >= 7 && ratio >= 26, "Expected ordinary Z790 rows 7 through 10 and a ratio from 26 through 44");
    std::string ratioText = std::to_string(ratio);
    if (edits) for (const auto &item : *edits) {
        if (item.first == "domain_2") option = editorNumber(item.second, 7, 10);
        else {
            check(item.first == "lineEdit_2", "Unknown or hidden Z790 ring/Atom editor");
            ratio = editorNumber(item.second, 26, 44);
            ratioText = item.second;
        }
    }
    std::string coreText;
    if (in.has("core_text")) {
        check(in.at("core_text").kind == Json::String, "Expected captured Core text");
        coreText = in.at("core_text").text;
    }
    const unsigned ordinal = windows && !coreText.empty() ? editorNumber(coreText, 0, 2) : 0u;
    const auto masks = coreMasks(in);
    unsigned maximum = 0, minimum = 0;
    if (in.has("ring_limits")) {
        const auto &limits = in.at("ring_limits");
        keys(limits, {"max", "min"});
        maximum = capture_json::uint(limits.at("max"), 127);
        minimum = capture_json::uint(limits.at("min"), 127);
        check(minimum <= maximum, "Expected an ordered pair of captured ring limits");
    }
    const auto row = std::to_string(option);
    const char *name = z790OcmbDomains()[option];
    r.panel = "intel_ctl";
    r.fields.emplace_back("domain_2", "Intel Controls", row, name);
    r.fields.emplace_back("lineEdit_2", "Write value", ratioText, ratioText);
    r.fields.emplace_back("lineEdit_75", "Core", coreText, coreText, false);
    r.fields.emplace_back("label_68", "Core", "Core", "Core", false);
    r.panelTextEdits.emplace_back("domain_2", "Intel Controls", row, 10, 7);
    r.panelTextEdits.emplace_back("lineEdit_2", "Write value", ratioText);
    // PE converts the stored Core edit even when it is hidden. Only rows 9/10 use it.
    if (windows) number(r, "converted_core", "Captured Core ordinal", ordinal);
    if (option < 9) {
        // The fixed originals reach two distinct helpers. Their internals were not observed.
        number(r, "setter_argument", name, ratio);
    } else {
        if (windows && ordinal >= masks.size()) {
            state(r, "Core mask", false);
            return;
        }
        if (windows) maskLookup(r, "limit_read_mask", "Ring limit read Core mask", ordinal, masks);
        if (!in.has("ring_limits")) {
            state(r, "ring limits", false);
            return;
        }
        check(option == 9 ? ratio <= maximum : ratio >= minimum,
              "Selected ratio would cross the opposite limit in this ordinary capture");
        number(r, "ring_limit_before_max", "Captured Max Ring Ratio", maximum);
        number(r, "ring_limit_before_min", "Captured Min Ring Ratio", minimum);
        if (windows) maskLookup(r, "limit_apply_mask", "Ring limit Apply Core mask", ordinal, masks);
        // Only these named bytes of the mock change. No register operation is constructed.
        number(r, "ring_limit_max", "Max Ring Ratio", option == 10 ? ratio : maximum);
        number(r, "ring_limit_min", "Min Ring Ratio", option == 9 ? ratio : minimum);
    }
    r.fields.emplace_back("notice", "Information", "Write", "Applied!");
    state(r, "Write", true);
}

struct Getter {
    unsigned ratio = 0;
    std::size_t reads = 0;
    const char *waiting = "ready reply";
};

Getter getter(const Json &input, bool windows) {
    keys(input, {"poll", "after_ready"});
    const auto &poll = input.at("poll");
    check(poll.kind == Json::Array && poll.items.size() <= 64, "Expected up to 64 captured poll replies");
    Getter g;
    for (const auto &v : poll.items) {
        check(g.waiting != nullptr, "Poll replies follow a captured ready reply");
        const auto word = adl_mmio::word64(v);
        ++g.reads;
        if (!(word >> 63)) {
            g.ratio = static_cast<unsigned>(word & 255u);
            g.waiting = nullptr;
        }
    }
    const bool extra = input.has("after_ready") && input.at("after_ready").kind != Json::Null;
    if (extra) {
        check(!g.waiting, "Independent ring/Atom reply requires a ready poll");
        const auto word = adl_mmio::word64(input.at("after_ready"));
        // PE consumes one further reply without polling it. ELF already has the ratio.
        if (windows) {
            ++g.reads;
            g.ratio = static_cast<unsigned>(word & 255u);
        }
    } else if (windows && !g.waiting) g.waiting = "post-ready reply";
    return g;
}

bool returned(BoardPanelResult &r, const Getter &g, const char *name) {
    const std::string count = std::to_string(g.reads);
    r.fields.emplace_back(std::string(name) + "_reads_used", "Consumed replies", count, count, false);
    if (!g.waiting) return true;
    state(r, std::string(name) + " " + g.waiting, false);
    return false;
}

void read(const Json &in, BoardPanelResult &r, bool windows) {
    const auto &v = in.at("view");
    check(v.kind == Json::String, "Expected a named Z790 read view");
    const auto &view = v.text;
    r.panel = view == "atom-panel" ? "intel_ctl" : "intel_report";
    if (view == "report") {
        keys(in, {"pci_device", "hedt_bdf", "source_build", "view", "ring", "atom"});
        const auto ring = getter(in.at("ring"), windows);
        const auto atom = getter(in.at("atom"), windows);
        if (!returned(r, ring, "ring")) return;
        number(r, "Rd_150max_ring_ratio", "Rd_150max_ring_ratio ", ring.ratio);
        if (!returned(r, atom, "atom")) return;
        number(r, "Rd_150max_atom_ratio", "Rd_150max_atom_ratio ", atom.ratio);
    } else if (view == "atom-panel") {
        keys(in, {"pci_device", "hedt_bdf", "source_build", "view", "atom"});
        const auto atom = getter(in.at("atom"), windows);
        if (!returned(r, atom, "atom")) return;
        number(r, "atom_panel_ratio", "OCMB Max Atom Ratio", atom.ratio);
    } else {
        const bool combined = view == "ring-report";
        check(combined || view == "ring-vector", "Unsupported Z790 ring/Atom read view");
        if (combined) keys(in, {"pci_device", "hedt_bdf", "source_build", "view", "ring", "limit_word"});
        else keys(in, {"pci_device", "hedt_bdf", "source_build", "view", "limit_word"});
        const auto &limit = in.at("limit_word");
        const auto word = limit.kind == Json::Null ? UINT64_C(0) : adl_mmio::word64(limit);
        unsigned candidate = 0;
        if (combined) {
            const auto ring = getter(in.at("ring"), windows);
            if (!returned(r, ring, "ring")) return;
            candidate = ring.ratio;
            number(r, "ocmb_ring_candidate", "OCMB Max Ring Ratio", candidate);
        }
        if (limit.kind == Json::Null) {
            state(r, "ring limits", false);
            return;
        }
        // Both legacy vector builders publish the complete bytes in max, min order.
        const auto maximum = static_cast<unsigned>(word & 255u);
        number(r, "ring_limit_max", "Max Ring Ratio", maximum);
        number(r, "ring_limit_min", "Min Ring Ratio", static_cast<unsigned>((word >> 8) & 255u));
        if (combined) number(r, "reported_ring_ratio", "Reported ring ratio", candidate ? std::min(candidate, maximum) : maximum);
    }
    state(r, view, true);
}
}

void decodeR7Z790B(const Json &in, BoardPanelResult &r, const Edits *overrides) {
    check(r.board == "z790" && r.pciVendor == 0x8086 && capture_json::uint(in.at("pci_device"), UINT16_MAX) == 0xa700 &&
          capture_json::equals(in.at("hedt_bdf"), Json::Number, "-1"), "Expected the original Intel A700 non-HEDT menu");
    const auto &build = in.at("source_build");
    const bool windows = capture_json::equals(build, Json::String, "windows-1506");
    check(windows || capture_json::equals(build, Json::String, "linux-1506"), "Unknown Z790 ring/Atom source build");
    if (r.action == "ocmb-ring-atom-apply") apply(in, r, windows, overrides);
    else {
        check(r.action == "ocmb-ring-atom-read" && (!overrides || overrides->empty()), "Expected a read-only Z790 ring/Atom view");
        read(in, r, windows);
    }
}
} }
