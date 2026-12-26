// SPDX-License-Identifier: GPL-2.0-only
#include "r6_z790_a.h"
#include "r5_z790_a.h"

namespace octool { namespace core { namespace adl_refresh {
const char Format[] = "octool-intel-adl-refresh-rows-v1";

const std::vector<adl_mmio::Field> &fields() {
    // timings_adl, ELF 0x8ad337..0x8ad364. The four E438 entries each invoke
    // Read_MMIO. An earlier return at the same offset cannot supply a later row.
    static const std::vector<adl_mmio::Field> layout = [] {
        auto rows = adl_reset::fields();
        rows.insert(rows.end(), {
            {"tAONPD", 0xe074, 0, 5},
            // legacy_quirk: z790_adl_zqcs_label_ignores_dram_type.
            // The original always uses the tZQCS label, including for DDR5.
            {"tZQCS", 0xe448, 10, 20},
            {"oref_ri", 0xe438, 0, 7}, {"refresh_hp_wm", 0xe438, 8, 11},
            {"refresh_panic_wm", 0xe438, 12, 15}, {"tREFIx9", 0xe438, 24, 31}
        });
        return rows;
    }();
    return layout;
}

void parseContext(const capture_json::Json &data, IntelAdlTimingCapture &capture) {
    if (data.has("simulated_d800_type"))
        capture.madD800Type = static_cast<int>(capture_json::uint(data.at("simulated_d800_type"), 7));
}

std::string contextJson(const IntelAdlTimingCapture &capture) {
    std::string out;
    if (capture.madD800Type >= 0)
        out = ",\"simulated_d800_type\":" + std::to_string(capture.madD800Type);
    if (capture.hasSelection) {
        // legacy_quirk: z790_adl_times_omits_three_stored_labels. All 44
        // descriptors print. The loop for ordinals 33..35 does not append
        // names to this+0x28. This is the original layout, including when
        // a captured index-1 read stops before the remaining transactions.
        out += ",\"adl_times_layout\":{\"formatted_rows\":44,\"descriptor_count\":44,"
               "\"stored_label_count\":41,\"first_omitted_ordinal\":33,"
               "\"omitted_stored_labels\":[\"tRPab_ext\",\"tPPD\",\"trefsbrd\"],"
               "\"first_rtl_descriptor_ordinal\":36,\"first_stored_rtl_ordinal\":33}";
    }
    return out;
}
} } }
