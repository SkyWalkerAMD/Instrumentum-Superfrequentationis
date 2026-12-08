// SPDX-License-Identifier: GPL-2.0-only
#include "r6_z790_b.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"
#include "r4_z790_a.h"
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace octool { namespace core {
const std::array<const char *, 19> &z790OcmbDomains() {
    // intel_ctl constructs the complete domain_2 vector at 0x84a0cc and inserts it in order at 0x84c1f3.
    static const std::array<const char *, 19> items{{
        "PL1", "PL2", "TAU", "ICCMAX", "ICCMAX Unlimit", "OCMB Final VF Ratio",
        "OCMB Max Per Core Ratio", "OCMB Max Ring Ratio", "OCMB Max Atom Ratio", "Min Ring Ratio",
        "Max Ring Ratio", "OS Max Ratio", "HWP Min Ratio", "HWP Max Ratio", "BCLK Aware",
        "Disable Ring DownBin", "Disable TVB Clipping", "Disable TVB V Opt", "Disable TVB Vmax Stress"
    }};
    return items;
}

namespace {
using capture_json::Json;
using capture_json::check;
using Edits = std::map<std::string, std::string>;
constexpr std::uint64_t full = UINT64_MAX;
constexpr std::uint64_t busy = UINT64_C(1) << 63;
constexpr std::int64_t global = -1;

const std::string &stringValue(const Json &v) {
    check(v.kind == Json::String, "Expected ratio capture text");
    return v.text;
}
bool boolean(const Json &v) {
    check(v.kind == Json::Boolean, "Expected ratio capture flag");
    return v.text == "true";
}
std::string hex64(std::uint64_t n) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0x" << std::hex << std::setw(16) << std::setfill('0') << n;
    return out.str();
}

struct Word {
    std::uint64_t bits, known;
    std::string text() const {
        std::string s = hex64(bits);
        for (unsigned i = 0; i < 16; ++i)
            if (((known >> (4 * i)) & 15u) != 15u) s[17 - i] = '?';
        return s;
    }
};

Word transfer(const Json &v, Word previous) {
    if (v.kind == Json::Null) return previous; // Returned wrapper with no assignments at the call boundary.
    if (v.kind != Json::Object) return {adl_mmio::word64(v), full};
    const Json &length = v.at("transfer_result");
    const unsigned n = capture_json::equals(length, Json::Number, "-1") ? 0u : capture_json::uint(length, 8);
    const auto arrived = adl_mmio::word64(v.at("transfer_word"));
    const auto mask = n == 8 ? full : (UINT64_C(1) << (8 * n)) - 1;
    // legacy_quirk z790_ratio_short_read_copies_stack_suffix. Rdmsr/RdmsrTx copy the
    // entire native stack slot, including the bytes the mock read did not supply.
    if (v.has("stack_seed") && v.at("stack_seed").kind != Json::Null)
        return {(arrived & mask) | (adl_mmio::word64(v.at("stack_seed")) & ~mask), full};
    return {arrived & mask, mask};
}

struct Boundary {};
std::string cpuLabel(std::int64_t cpu) { return cpu == global ? "global" : "CPU " + std::to_string(cpu); }

class Mailbox {
    BoardPanelResult &panel;
    const std::vector<Json> &reads;
    std::vector<bool> accepts;
    std::size_t consumed = 0, gets = 0, sets = 0;
public:
    Word word{0, full};
    Mailbox(const Json &in, BoardPanelResult &result) : panel(result), reads(in.at("reads").items) {
        check(in.at("reads").kind == Json::Array, "Expected ratio read sequence");
        if (in.has("set_accepts")) {
            const auto &values = in.at("set_accepts");
            check(values.kind == Json::Array, "Expected ratio SET acceptance sequence");
            for (const auto &v : values.items) accepts.push_back(boolean(v));
        }
        if (in.has("wrapper_ok"))
            panel.fields.emplace_back("wrapper_ok", "Simulated MSR wrapper status",
                                      boolean(in.at("wrapper_ok")) ? "true" : "false", "ignored by original caller");
    }
    void stop(const char *kind, const std::string &where) {
        panel.fields.emplace_back("boundary", "Original execution boundary", kind, where);
        panel.detail = where;
        throw Boundary{};
    }
    void range(const char *vector, std::uint32_t index, std::size_t size) {
        // get_Group/get_Processor_Mask sign-extend the int index before their size_t comparison.
        const auto extended = index & UINT32_C(0x80000000) ? UINT64_C(0xffffffff00000000) | index : index;
        panel.fields.emplace_back("boundary_index", "Checked vector index", std::to_string(index), hex64(extended));
        panel.fields.emplace_back("boundary_size", "Checked vector size", std::to_string(size), std::to_string(size));
        stop("std::out_of_range", vector);
    }
    void ready(const char *phase, std::int64_t cpu) {
        do {
            read(phase, cpu);
            if (!(word.known & busy)) stop("unconfirmed_busy", phase);
        } while (word.bits & busy);
    }
    void read(const char *phase, std::int64_t cpu) {
        if (consumed == reads.size()) stop("capture_end", phase);
        word = transfer(reads[consumed], word);
        const auto key = "read_" + std::to_string(consumed++);
        panel.fields.emplace_back(key, cpuLabel(cpu), word.text(), phase);
        if (word.known != full)
            panel.fields.emplace_back(key + "_mask", "Known returned bits", hex64(word.known), hex64(word.known));
    }
    void issue(unsigned cmd, std::int64_t cpu, std::uint32_t keep = 0, std::uint32_t bits = 0) {
        const auto high = (UINT64_C(0x80000000) | cmd) << 32;
        word = {high | (word.bits & keep) | bits, ~std::uint64_t(keep) | (word.known & keep)};
        if ((cmd & 1u) == 0u) {
            panel.fields.emplace_back("get_" + std::to_string(gets++), cpuLabel(cpu), word.text(), "GET");
        } else {
            const bool accepted = sets >= accepts.size() || accepts[sets];
            const auto key = "set_" + std::to_string(sets++);
            panel.fields.emplace_back(key, cpuLabel(cpu), word.text(), accepted ? "accepted" : "rejected");
            if (word.known != full)
                panel.fields.emplace_back(key + "_mask", "Known submitted bits", hex64(word.known), hex64(word.known));
        }
    }
    void finish(bool edited) const {
        check(edited || consumed == reads.size(), "Extra ratio reads after the original operation");
    }
};

struct Topology {
    const Json &groups, &targets;
    std::size_t lookups = 0;
    explicit Topology(const Json &in) : groups(in.at("groups")), targets(in.at("targets")) {
        check(groups.kind == Json::Array && targets.kind == Json::Array, "Expected independent group and target vectors");
        for (const auto &group : groups.items) capture_json::uint(group, UINT16_MAX);
        for (const auto &target : targets.items) capture_json::uint(target, UINT32_MAX);
    }
    std::int64_t lookup(std::uint32_t index, Mailbox &bus, BoardPanelResult &p) {
        const auto suffix = std::to_string(lookups++);
        p.fields.emplace_back("group_index_" + suffix, "Group vector lookup", std::to_string(index), std::to_string(index));
        if (index >= groups.items.size()) bus.range("group", index, groups.items.size());
        p.fields.emplace_back("group_" + suffix, "Topology group", std::to_string(capture_json::uint(groups.items[index], UINT16_MAX)),
                              "group resolved before target");
        p.fields.emplace_back("target_index_" + suffix, "Target vector lookup", std::to_string(index), std::to_string(index));
        if (index >= targets.items.size()) bus.range("target", index, targets.items.size());
        const std::int64_t cpu = capture_json::uint(targets.items[index], UINT32_MAX);
        const auto signedCpu = cpu <= INT32_MAX ? cpu : cpu - INT64_C(4294967296);
        p.fields.emplace_back("target_" + suffix, "Simulated CPU target", std::to_string(cpu),
                              "/dev/cpu/" + std::to_string(signedCpu) + "/msr");
        return cpu;
    }
};

void writeRatio(const Json &in, BoardPanelResult &p, Mailbox &bus, const Edits *edits) {
    std::string ratioText = stringValue(in.at("value_text")), coreText = stringValue(in.at("core_text"));
    unsigned option = capture_json::uint(in.at("option"), 6);
    check(option == 5 || option == 6, "Expected original OCMB ratio index 5 or 6");
    const auto count = capture_json::uint(in.at("core_count"), UINT32_MAX);
    Topology topo(in);
    if (edits) for (const auto &item : *edits) {
        if (item.first == "lineEdit_2") ratioText = item.second;
        else if (item.first == "lineEdit_75") coreText = item.second;
        else if (item.first == "domain_2") {
            check(item.second == "5" || item.second == "6", "Unsupported OCMB ratio selection");
            option = item.second == "5" ? 5u : 6u;
        } else check(false, "Unknown OCMB ratio control");
    }
    p.panel = "intel_ctl";
    const bool vf = option == 5;
    const auto row = std::to_string(option);
    p.fields.emplace_back("domain_2", "Intel Controls", row, z790OcmbDomains()[option]);
    p.fields.emplace_back("lineEdit_2", "Write value", ratioText, ratioText);
    p.fields.emplace_back("lineEdit_75", "Core", coreText, coreText, vf);
    p.fields.emplace_back("label_68", "Core", "Core", "Core", vf);
    p.panelTextEdits.emplace_back("domain_2", "Intel Controls", row, 6, 5);
    p.panelTextEdits.emplace_back("lineEdit_2", "Write value", ratioText);
    p.panelTextEdits.emplace_back("lineEdit_75", "Core", coreText);
    if (ratioText.empty()) {
        p.fields.emplace_back("notice", "Warning", "Error", "Nothing to Write!");
        return;
    }
    const auto ratio = static_cast<std::uint32_t>(boardQtEditNumber(ratioText, false));
    p.fields.emplace_back("converted_ratio", "Unsigned input", std::to_string(ratio), std::to_string(ratio & 255u));
    if (vf) {
        const bool selected = !coreText.empty();
        // legacy_quirk z790_ratio_bad_core_text_converts_to_zero. The source tests for empty text,
        // then calls QString::toUInt with a null conversion-status pointer.
        const auto index = static_cast<std::uint32_t>(boardQtEditNumber(coreText, false));
        if (selected) p.fields.emplace_back("selected_core", "Converted Core index", std::to_string(index), std::to_string(index));
        // legacy_quirk z790_ratio_override_precedes_core_bounds. The mode transition is issued
        // even when the subsequent group/target selection throws.
        bus.issue(0x14, global);
        bus.ready("override_ready", global);
        bus.read("override_operand", global);
        bus.issue(0x15, global, ~UINT32_C(8), selected ? 8u : 0u);
        bus.ready("override_set_ready", global);
        const auto cpu = selected ? topo.lookup(index, bus, p) : global;
        if (selected) {
            bus.word = {UINT64_C(0x8000001000000000), full}; // New Wr_150maxratio_masked frame.
            bus.ready("selected_pre_ready", cpu);
        }
        bus.issue(0x10, cpu);
        bus.ready(selected ? "selected_ratio_ready" : "global_ratio_ready", cpu);
        bus.issue(0x11, cpu, UINT32_C(0xffffff00), ratio & 255u);
        if (selected) bus.ready("selected_set_ready", cpu);
        p.detail = "OCMB Final VF Ratio helper returned";
        return;
    }
    // legacy_quirk z790_ratio_max_per_core_ignores_core_editor. Row 6 uses the length of
    // the original topology byte vector, then performs independent group and target lookups.
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto cpu = topo.lookup(i, bus, p);
        bus.issue(0x1c, cpu);
        bus.ready("bulk_first_ready", cpu);
        // legacy_quirk z790_ratio_bulk_second_get_supplies_payload. A second query resets
        // both output words; its reply contributes the preserved upper 24 payload bits.
        bus.issue(0x1c, cpu);
        bus.ready("bulk_second_ready", cpu);
        bus.issue(0x1d, cpu, UINT32_C(0xffffff00), ratio & 255u);
    }
    // legacy_quirk z790_ratio_bulk_rejected_or_empty_still_applied. The shared slot shows this
    // notice after the loop regardless of its iteration count or any mock write outcomes.
    p.fields.emplace_back("notice", "Information", "Write", "Applied!");
    p.detail = "OCMB Max Per Core Ratio loop returned";
}

double finiteNumber(const Json &v) {
    check(v.kind == Json::Number, "Expected captured granular frequency adjustment");
    std::istringstream in(v.text);
    in.imbue(std::locale::classic());
    double result = 0;
    in >> result;
    check(in && in.eof() && std::isfinite(result), "Invalid granular frequency adjustment");
    return result;
}

void readRatio(const Json &in, BoardPanelResult &p, Mailbox &bus) {
    const auto &view = stringValue(in.at("view"));
    const bool isGlobal = view == "global-refresh" || view == "global-report";
    check(isGlobal || view == "panel" || view == "report", "Unsupported OCMB readback window");
    p.panel = view == "global-report" || view == "report" ? "intel_report" : "intel_ctl";
    if (isGlobal) {
        bus.issue(0x10, global);
        bus.ready("read_global_ready", global);
        bus.read("read_global_operand", global);
    } else {
        Topology topo(in);
        const auto i = capture_json::uint(in.at("ordinal"), UINT32_MAX);
        if (view == "panel" && in.has("has_edit") && !boolean(in.at("has_edit"))) bus.range("panel_edits", 0, 0);
        const auto cpu = topo.lookup(i, bus, p);
        bus.issue(0x1c, cpu);
        bus.ready("read_per_core_ready", cpu);
    }
    if ((bus.word.known & 255u) != 255u) bus.stop("unconfirmed_payload", "ratio low byte");
    const auto ratio = std::to_string(bus.word.bits & 255u);
    if (view == "report") {
        if (!in.has("granular_minus") || in.at("granular_minus").kind == Json::Null)
            bus.stop("capture_end", "get_granular_frequency_minus");
        std::ostringstream display;
        display.imbue(std::locale::classic());
        const auto adjustment = finiteNumber(in.at("granular_minus"));
        display << static_cast<double>(bus.word.bits & 255u) - adjustment / 100.0;
        p.fields.emplace_back("ratio", "Core " + std::to_string(capture_json::uint(in.at("ordinal"), UINT32_MAX))
                              + " Ratio", ratio, display.str());
    } else p.fields.emplace_back(isGlobal ? "global_sample" : "ratio", isGlobal ? "Global ratio" : "Core ratio", ratio, ratio);
    p.detail = "Independent OCMB ratio read returned";
}
}

void decodeR6Z790B(const Json &inputs, BoardPanelResult &result, const Edits *overrides) {
    check(result.pciVendor == 0x8086 && capture_json::uint(inputs.at("pci_device"), UINT16_MAX) == 0xa700 &&
          capture_json::equals(inputs.at("hedt_bdf"), Json::Number, "-1"), "Expected original Z790 A700 non-HEDT menu");
    Mailbox bus(inputs, result);
    try {
        if (result.action == "ocmb-ratio-write") writeRatio(inputs, result, bus, overrides);
        else {
            check(result.action == "ocmb-ratio-read" && (!overrides || overrides->empty()), "Unsupported OCMB readback or edit");
            readRatio(inputs, result, bus);
        }
        bus.finish(overrides && !overrides->empty());
    } catch (const Boundary &) {
        // A captured hardware wait or original vector throw preserves all preceding UI/bus state.
    }
}
} }
