// SPDX-License-Identifier: GPL-2.0-only
#include "r7_z790_c.h"
#include "bounded_json.h"
#include "r4_z790_b.h"

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
constexpr unsigned Ranks = 8;

// In timings_adl3 each row has its own successful reply, even when two
// consecutive rows use the same mailbox index. The order is the formatter's.
const std::vector<IntelAdlTimingField> &reportLayout() {
    static const auto layout = [] {
        auto fields = adl_primary::fields();
        fields.push_back(intelAdlTimingFields()[0]); // CMD Rate
        fields.insert(fields.end(), {
            {"tRRD_sg", 8, 9, 14, 0},    {"tRRD_dg", 8, 15, 21, 0},
            {"tRFC", 1, 18, 30, 0},      {"tREFi", 1, 0, 17, 0},
            {"tRTP", 6, 13, 19, 0},      {"tFAW", 8, 0, 8, 0},
            {"tCKE", 15, 0, 6, 0},       {"tWCL", 17, 24, 31, 0},
            {"tRDRD_sg", 9, 0, 6, 0},    {"tRDRD_dg", 9, 8, 14, 0},
            {"tRDWR_sg", 10, 0, 7, 0},   {"tRDWR_dg", 10, 8, 15, 0},
            {"tWRWR_sg", 12, 0, 6, 0},   {"tWRWR_dg", 12, 8, 14, 0},
            {"tWRRD_sg", 11, 0, 8, 0},   {"tWRRD_dg", 11, 9, 17, 0},
            {"tRDRD_dr", 9, 16, 23, 0},  {"tRDRD_dd", 9, 24, 31, 0},
            {"tRDWR_dr", 10, 16, 23, 0}, {"tRDWR_dd", 10, 24, 31, 0},
            {"tWRWR_dr", 12, 16, 22, 0}, {"tWRWR_dd", 12, 24, 31, 0},
            {"tWRRD_dr", 11, 18, 24, 0}, {"tWRRD_dd", 11, 25, 31, 0},
            {"tPRPDEN", 16, 27, 31, 0},  {"tRDPDEN", 15, 21, 28, 0},
            {"tWRPDEN", 16, 0, 9, 0},    {"tCPDED", 21, 24, 28, 0}
        });
        fields.push_back(intelAdlTimingFields()[1]); // tRPab_ext
        fields.push_back(intelAdlTimingFields(2)[2]); // tPPD
        fields.push_back({"trefsbrd", 8, 24, 31, 0});
        for (unsigned rank = 0; rank < Ranks; ++rank) {
            const unsigned low = (rank % 4) * 8;
            fields.push_back({nullptr, 13 + rank / 4, low, low + 7, 0});
        }
        return fields;
    }();
    return layout;
}

const char *channelName(unsigned target) {
    // The target ID order differs from the original channel selector order.
    static const char *const channels[] = {"MC0 CH0", "MC1 CH0", "MC0 CH1", "MC1 CH1"};
    return channels[target - 1];
}

struct ReportPage {
    unsigned target = 0;
    std::vector<BoardPanelField> rows;
};

ReportPage readPage(const Json &page) {
    check(page.kind == Json::Object && page.members.size() == 2, "Expected an ADL Times target and rows");
    ReportPage report;
    report.target = capture_json::uint(page.at("target"), 4);
    check(report.target >= 1, "Expected an ADL Times target between 1 and 4");
    const auto &rows = page.at("rows");
    const auto &layout = reportLayout();
    check(rows.kind == Json::Array && rows.items.size() <= layout.size(), "Invalid ADL Times report length");
    for (std::size_t ordinal = 0; ordinal < rows.items.size(); ++ordinal) {
        const auto &row = rows.items[ordinal];
        check(row.kind == Json::Object && row.members.size() == 2, "Expected a timing label and successful reply");
        const auto &field = layout[ordinal];
        const std::string label = field.name ? std::string(field.name) :
            std::string("Round Trip Latency ") + channelName(report.target) + " R" +
                std::to_string(ordinal - (layout.size() - Ranks));
        check(capture_json::equals(row.at("label"), Json::String, label.c_str()),
              "ADL Times row label, order or channel differs from the selected report");
        const auto &payload = row.at("ready_low");
        IntelAdlTimingTransaction ready;
        ready.reads.push_back(capture_json::word(payload));
        IntelMemoryValue value;
        IntelAdlTimingResult decoded;
        decodeIntelAdlTimingReply(ready, field, value, decoded);
        report.rows.emplace_back("report_row_" + std::to_string(ordinal), label, payload.text,
                                 std::to_string(value.encoded + field.displayBias));
    }
    return report;
}
}

void decodeR7Z790C(const Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides) {
    check(result.board == "z790" && result.pciVendor == 0x8086 && result.action == "adl-times-channel-report",
          "Expected an Intel Z790 ADL Times channel report");
    check(!overrides, "ADL Times channel reports are read-only");
    const bool hasPrevious = inputs.has("previous");
    check(inputs.kind == Json::Object && inputs.members.size() == (hasPrevious ? 3u : 2u) &&
          capture_json::equals(inputs.at("source_build"), Json::String, "linux-1506"),
          "Expected the captured Linux ADL Times report format");
    const auto refresh = readPage(inputs.at("refresh"));
    const auto previous = hasPrevious ? readPage(inputs.at("previous")) : ReportPage{};
    const auto expected = reportLayout().size();
    check(!hasPrevious || previous.rows.size() == expected, "The previous ADL Times report must be complete");
    // An incomplete offline capture supplies no replacement page. Retaining
    // the last complete report is application behavior, not an original trace.
    const bool complete = refresh.rows.size() == expected;
    const auto &display = complete ? refresh : previous;
    result.panel = "ADL Times";
    result.fields.emplace_back("requested_target", "Requested channel", std::to_string(refresh.target),
                               channelName(refresh.target));
    result.fields.emplace_back("capture_state", "Report publication", std::to_string(refresh.rows.size()),
                               complete ? "published" : (hasPrevious ? "retained" : "pending"));
    if (display.target) {
        result.fields.emplace_back("displayed_target", "Displayed channel", std::to_string(display.target),
                                   channelName(display.target));
        result.fields.insert(result.fields.end(), display.rows.begin(), display.rows.end());
    }
    result.detail = complete ? "Complete Linux ADL Times report." :
        (hasPrevious ? "Incomplete capture. Showing the previous complete report."
                     : "Incomplete capture. No previous report was supplied.");
}
} }
