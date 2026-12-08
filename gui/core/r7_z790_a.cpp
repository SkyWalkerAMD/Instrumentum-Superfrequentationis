// SPDX-License-Identifier: GPL-2.0-only
#include "r7_z790_a.h"
#include "r5_z790_a.h"
#include "r6_z790_a.h"
#include <cmath>
#include <limits>
#include <locale>
#include <sstream>

namespace octool { namespace core {
using capture_json::Json;
using capture_json::check;

namespace adl_self_refresh {
const char Format[] = "octool-intel-adl-self-refresh-rows-v1";

const std::vector<adl_mmio::Field> &fields() {
    // timings_adl 0x8ad924..0x8ada54 obtains a new word for every descriptor,
    // including three E440 reads and five E444 reads with nonsequential flags.
    static const std::vector<adl_mmio::Field> layout = [] {
        auto rows = adl_refresh::fields();
        rows.insert(rows.end(), {
            {"tXSDLL", 0xe440, 0, 12}, {"tZQOPER", 0xe440, 13, 23}, {"tMOD", 0xe440, 24, 30},
            {"Ref_interval", 0xe444, 0, 12}, {"Ref_stagger_en", 0xe444, 15, 15},
            {"ref_stagger_mode", 0xe444, 16, 16}, {"Disable_stolen_refresh", 0xe444, 13, 13},
            {"en_ref_type_display", 0xe444, 14, 14}, {"ODT_Read_Duration", 0xe070, 0, 3},
            {"ODT_Read_Delay", 0xe070, 4, 7}, {"ODT_Write_Duration", 0xe070, 8, 11},
            {"ODT_Write_Delay", 0xe070, 12, 15}, {"dis_odt", 0xe028, 12, 12},
            {"dis_async_odt", 0xe02c, 4, 4}, {"Write_Early_ODT", 0xe074, 6, 6}
        });
        return rows;
    }();
    return layout;
}

void validate(const Json &data, const IntelAdlTimingCapture &capture) {
    check(!data.has("following_read") && !data.has("trefi_sources") && !data.has("trefsbrd_sources"),
          "The self-refresh group records each timing call in mmio_reads");
    for (std::size_t i = 0; i < capture.mmioRows.size(); ++i) {
        if (adl_reset::stops(capture.mmioRows[i]))
            check(i + 1 == capture.mmioRows.size() && !capture.mmioSetTextObserved,
                  "Timing calls or publication follow an unfinished observation");
    }
}

std::string originalLine(const adl_mmio::Field &field, unsigned value) {
    std::string text(field.name);
    text.resize(50, ' ');
    return text + std::to_string(value);
}
}

namespace {
struct ReportCore {
    bool performance;
    unsigned group, target;
};

const std::vector<Json> &array(const Json &object, const char *key) {
    const auto &value = object.at(key);
    check(value.kind == Json::Array, "Expected a report observation array");
    return value.items;
}

bool flag(const Json &object, const char *key) {
    const auto &value = object.at(key);
    check(value.kind == Json::Boolean, "Expected a report capability flag");
    return value.text == "true";
}

std::string numberText(double value) {
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << value;
    return stream.str();
}

double baseClock(const Json &value) {
    check(value.kind == Json::Number, "Expected the captured base clock in MHz");
    std::istringstream stream(value.text);
    stream.imbue(std::locale::classic());
    double clock = 0;
    stream >> clock;
    check(stream && stream.eof() && std::isfinite(clock) && clock > 0, "Invalid base clock in MHz");
    return clock;
}

std::vector<ReportCore> topology(const Json &in, BoardPanelResult &out) {
    const auto &types = array(in, "type_codes");
    const auto &groups = array(in, "group_by_ordinal");
    const auto &targets = array(in, "target_by_ordinal");
    check(groups.size() == types.size() && targets.size() == types.size(), "Incomplete per-core topology");
    std::vector<ReportCore> cores;
    for (std::size_t i = 0; i < types.size(); ++i) {
        const auto code = capture_json::uint(types[i], UINT8_MAX);
        check(code == 0x40 || code == 0x20, "Expected a captured P or E core type");
        const ReportCore core{code == 0x40, capture_json::uint(groups[i], UINT16_MAX),
                              capture_json::uint(targets[i], UINT32_MAX)};
        cores.push_back(core);
        const auto identity = std::string(core.performance ? "P" : "E") + " / group " +
                              std::to_string(core.group) + " / target " + std::to_string(core.target);
        out.fields.emplace_back("topology_" + std::to_string(i), "Core" + std::to_string(i) + " topology",
                                core.performance ? "0x40" : "0x20", identity);
    }
    return cores;
}

// get_granular_frequency_minus 0x381e80. The conversion to an integer occurs
// after multiplying by 100, including for the two repeating binary64 steps.
double granularMHz(unsigned word, bool performance) {
    static const double step[] = {100.0, 100.0, 50.0, 100.0 / 3.0, 25.0, 100.0, 100.0 / 6.0, 100.0};
    const unsigned selector = word & 7u;
    const double scaled = step[selector] * ((word >> 8) & 255u) * 100.0;
    if (scaled == 0.0) return 0.0;
    const double remainder = (static_cast<unsigned>(scaled) % 10000u) / 100.0;
    // legacy_quirk: z790_granular_minus_changes_sign_by_core_class.
    if (!performance) return remainder;
    if (scaled < 10004.0) return scaled / 100.0 - 100.0;
    // legacy_quirk: z790_granular_zero_remainder_selector_zero.
    return selector > remainder ? -remainder : remainder - 100.0;
}

struct Reply {
    bool known;
    unsigned value;
    std::string text;
};

class ReportReads {
    const std::vector<Json> &observations;
    std::size_t consumed = 0;
    std::string missingCommand;
    std::size_t missingOrdinal = 0;
public:
    explicit ReportReads(const Json &in) : observations(array(in, "reads")) {}
    Reply next(const char *command, std::size_t ordinal, const ReportCore &core) {
        if (consumed == observations.size()) {
            if (missingCommand.empty()) {
                missingCommand = command;
                missingOrdinal = ordinal;
            }
            return {false, 0, "unobserved"};
        }
        const auto &read = observations[consumed++];
        check(capture_json::equals(read.at("command"), Json::String, command) &&
              capture_json::uint(read.at("ordinal"), UINT32_MAX) == ordinal &&
              capture_json::uint(read.at("target"), UINT32_MAX) == core.target,
              "Report reply disagrees with the expected command, ordinal or target");
        const auto &raw = read.at("ready_low");
        if (raw.kind == Json::Null) return {false, 0, "unobserved"};
        return {true, capture_json::word(raw), raw.text};
    }
    bool ended() const { return !missingCommand.empty(); }
    void finish(BoardPanelResult &out) const {
        check(consumed == observations.size(), "Extra reply after the captured report section");
        if (ended()) {
            out.detail = "Capture ended at Core" + std::to_string(missingOrdinal) + " " + missingCommand;
            out.fields.emplace_back("boundary", "Capture end", missingCommand, out.detail);
        }
    }
};

void detailReport(const Json &in, const std::vector<ReportCore> &cores, ReportReads &reads, BoardPanelResult &out) {
    const bool ccp = flag(in, "ccp_support");
    out.detail = "Core Ratio and Granular down Mhz report";
    // refresh2 always fetches a correction for the ratio, even with CCP off.
    for (std::size_t i = 0; i < cores.size() && !reads.ended(); ++i) {
        const auto ratio = reads.next("0x1c", i, cores[i]);
        const auto adjustment = reads.next("0x26", i, cores[i]);
        const auto value = ratio.known && adjustment.known
            ? numberText((ratio.value & 255u) - granularMHz(adjustment.value, cores[i].performance) / 100.0)
            : "unobserved";
        const auto index = std::to_string(i);
        out.fields.emplace_back("ratio_" + index, "Core" + index + " Ratio", ratio.text + " / " + adjustment.text, value);
    }
    if (!ccp) return;
    for (std::size_t i = 0; i < cores.size() && !reads.ended(); ++i) {
        const auto adjustment = reads.next("0x26", i, cores[i]);
        const auto value = adjustment.known ? numberText(granularMHz(adjustment.value, cores[i].performance)) : "unobserved";
        const auto index = std::to_string(i);
        out.fields.emplace_back("granular_" + index, "Core" + index + " Granular down Mhz", adjustment.text, value);
    }
}

void frequencyReport(const Json &in, const std::vector<ReportCore> &cores, ReportReads &reads, BoardPanelResult &out) {
    const auto groupCount = capture_json::uint(in.at("group_count"), UINT32_MAX);
    check(groupCount > 0, "Expected a nonzero topology group count");
    const bool arl = flag(in, "arl");
    const unsigned config = capture_json::uint(in.at("first_config_word"), UINT32_MAX);
    const auto bclk = baseClock(in.at("bclk_mhz"));
    bool hasEfficiencyCore = false;
    for (const auto &core : cores) if (!core.performance) hasEfficiencyCore = true;
    out.detail = "Freq MHz formatted report column";
    out.fields.emplace_back("group_count", "Processor groups", std::to_string(groupCount), std::to_string(groupCount));
    // legacy_quirk: z790_ratio_report_granular_read_gates_differ. Both the
    // single- and multi-group ELF branches require ARL and the first config word.
    for (std::size_t i = 0; i < cores.size() && !reads.ended(); ++i) {
        const auto pll = reads.next("0x198", i, cores[i]);
        double ratio = (pll.value >> 8) & 255u;
        bool known = pll.known;
        auto raw = pll.text;
        if (arl && config) {
            const auto adjustment = reads.next("0x26", i, cores[i]);
            known = known && adjustment.known;
            ratio -= granularMHz(adjustment.value, cores[i].performance) / 100.0;
            raw += " / " + adjustment.text;
        }
        std::string display = "unobserved";
        if (known) {
            // refresh converts to a signed 32-bit frequency at 0x3253ba.
            const auto mhz = std::trunc(ratio * bclk);
            check(mhz >= std::numeric_limits<std::int32_t>::min() && mhz <= std::numeric_limits<std::int32_t>::max(),
                  "Frequency outside the supported report range");
            display = std::to_string(static_cast<std::int32_t>(mhz));
            if (hasEfficiencyCore) display.insert(0, cores[i].performance ? "P " : "E ");
        }
        const auto index = std::to_string(i);
        out.fields.emplace_back("frequency_" + index, "Core" + index + " Freq MHz", raw, display);
    }
}
}

void decodeR7Z790A(const Json &in, BoardPanelResult &out, const std::map<std::string, std::string> *edits) {
    check(!edits || edits->empty(), "Core reports are read-only");
    check(out.pciVendor == 0x8086 && capture_json::uint(in.at("pci_device"), UINT16_MAX) == 0xa700 &&
          capture_json::equals(in.at("hedt_bdf"), Json::Number, "-1"), "Expected the Intel A700 non-HEDT capture");
    const auto cores = topology(in, out);
    ReportReads reads(in);
    out.panel = "intel_report";
    if (out.action == "core-ratio-report") detailReport(in, cores, reads, out);
    else {
        check(out.action == "core-frequency-report", "Unknown Intel core report");
        frequencyReport(in, cores, reads, out);
    }
    reads.finish(out);
}
} }
