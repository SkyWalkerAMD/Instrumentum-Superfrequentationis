// SPDX-License-Identifier: GPL-2.0-only
#include "r5_z790_b.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"
#include "r4_z790_a.h"
#include <cstdint>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
constexpr std::uint64_t query = UINT64_C(0x8000001800000000);
constexpr std::uint64_t setCommand = UINT64_C(0x8000001900000000);
constexpr std::uint64_t busy = UINT64_C(1) << 63;

std::string hexWord(std::uint64_t word) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0x" << std::hex << std::setfill('0') << std::setw(16) << word;
    return out.str();
}

bool boolean(const Json &value) {
    check(value.kind == Json::Boolean, "Expected boolean TVB capture flag");
    return value.text == "true";
}

// A null entry is a returned Rdmsr that did not fill the output pointers.
// The end of the array means the call has not returned within the capture.
struct Reply {
    bool assigned;
    std::uint64_t word;
};

std::vector<Reply> getReplies(const Json &value) {
    check(value.kind == Json::Array, "Expected a sequence of TVB reads");
    std::vector<Reply> replies;
    for (const Json &item : value.items) {
        const bool assigned = item.kind != Json::Null;
        replies.push_back({assigned, assigned ? adl_mmio::word64(item) : 0});
    }
    return replies;
}

void awaiting(BoardPanelResult &result, const std::string &stage) {
    result.fields.emplace_back("awaiting", "Next observed MSR read", stage, "awaiting reply");
    result.detail = "Capture ends before the next MSR read returns";
}

void decodeWrite(const Json &inputs, const std::vector<Reply> &reads, BoardPanelResult &result,
                 const std::map<std::string, std::string> *overrides) {
    check(!inputs.has("rocket_lake"), "The Rocket Lake display predicate belongs to the report");
    const unsigned row = capture_json::uint(inputs.at("combo_index"), 18);
    check(row == 17 || row == 18, "Expected Intel Controls TVB combo index 17 or 18");
    const auto &capturedEdit = inputs.at("edit");
    check(capturedEdit.kind == Json::String, "Expected the original lineEdit_2 text");
    if (overrides) check(overrides->size() == overrides->count("lineEdit_2"), "Unexpected TVB edit control");
    const bool edited = overrides && !overrides->empty();
    const auto &edit = edited ? overrides->begin()->second : capturedEdit.text;
    std::vector<bool> accepts;
    if (inputs.has("set_accepts")) {
        const auto &list = inputs.at("set_accepts");
        check(list.kind == Json::Array, "Expected a sequence of simulated SET outcomes");
        for (const auto &item : list.items) accepts.push_back(boolean(item));
    }
    check(!capturedEdit.text.empty() || (reads.empty() && accepts.empty()),
          "Empty original edit precedes all TVB transactions");
    const std::string choice = row == 17 ? "Disable TVB V Opt" : "Disable TVB Vmax Stress";
    result.panel = "intel_ctl";
    result.fields.emplace_back("domain_2", "Intel Controls", std::to_string(row), choice);
    result.fields.emplace_back("lineEdit_2", "Write value", edit, edit);
    result.panelTextEdits.push_back({"lineEdit_2", "Write value", edit});
    if (edit.empty()) {
        result.fields.emplace_back("notice", "Warning", "Error", "Nothing to Write!");
        result.detail = "Empty edit returned before either mailbox helper";
        return;
    }
    // legacy_quirk z790_tvb_invalid_text_clears_disable_bits: the original passes nullptr for Qt's ok flag.
    const auto number = static_cast<std::uint32_t>(boardQtEditNumber(edit, false));
    result.fields.emplace_back("converted_uint", "Unsigned decimal input", std::to_string(number),
                               number ? "disable" : "clear disable bit");
    std::size_t cursor = 0, sets = 0;
    // legacy_quirk z790_tvb_voltage_opt_also_writes_vmax: option 17 submits two independent transactions.
    for (unsigned bit = row == 17 ? 3u : 4u; bit <= 4; ++bit) {
        const auto key = "bit" + std::to_string(bit);
        result.fields.emplace_back(key + "_get", "Write MSR 0x150", hexWord(query), "GET");
        std::uint64_t output = query;
        unsigned polls = 0;
        do {
            if (cursor == reads.size()) {
                check(accepts.size() <= sets, "An unobserved TVB SET cannot have a captured outcome");
                awaiting(result, key + ".poll");
                return;
            }
            const auto &reply = reads[cursor++];
            if (reply.assigned) output = reply.word;
            result.fields.emplace_back(key + "_poll_" + std::to_string(++polls), "Read MSR 0x150",
                                       hexWord(output), (output & busy) ? "busy" : "ready");
        } while (output & busy);
        if (cursor == reads.size()) {
            check(accepts.size() <= sets, "An unobserved TVB SET cannot have a captured outcome");
            awaiting(result, key + ".operand");
            return;
        }
        // legacy_quirk z790_tvb_second_read_overrides_ready_word: the second RDMSR can itself be busy or errored.
        const auto &operand = reads[cursor++];
        if (operand.assigned) output = operand.word;
        result.fields.emplace_back(key + "_operand", "Read MSR 0x150 for SET", hexWord(output),
                                   operand.assigned ? "returned" : "outputs retained");
        const auto mask = UINT32_C(1) << bit;
        const auto low = static_cast<std::uint32_t>(output);
        const std::uint32_t data = number ? low | mask : low & ~mask;
        const bool accepted = sets >= accepts.size() || accepts[sets];
        result.fields.emplace_back(key + "_set", "Write MSR 0x150", hexWord(setCommand | data),
                                   accepted ? "accepted" : "rejected");
        ++sets;
    }
    check(cursor == reads.size() && accepts.size() <= sets, "Extra TVB capture data after the Write slot returned");
    // legacy_quirk z790_tvb_rejected_set_still_reports_applied: neither SET has an original verification read.
    result.fields.emplace_back("notice", "Information", "Write", "Applied!");
    result.detail = "The Write slot returned after the captured SET calls";
}

void decodeReport(const Json &inputs, const std::vector<Reply> &reads, BoardPanelResult &result, bool wrapperOk) {
    check(!inputs.has("edit") && !inputs.has("combo_index") && !inputs.has("set_accepts"),
          "The independent TVB report has no Write-slot inputs");
    check(reads.size() <= 1, "The original TVB report reads MSR 0x150 exactly once");
    const bool rkl = inputs.has("rocket_lake") && boolean(inputs.at("rocket_lake"));
    result.panel = "intel_report";
    result.fields.emplace_back("report_get", "Write MSR 0x150", hexWord(query), "GET");
    result.fields.emplace_back("report_delay_us", "Original usleep", "1000", "1000 us");
    if (reads.empty()) { awaiting(result, "report.read"); return; }
    const auto &reply = reads.front();
    const std::uint32_t word = static_cast<std::uint32_t>(reply.word);
    const bool confirmed = reply.assigned && wrapperOk && !(reply.word & UINT64_C(0x800000ff00000000));
    result.fields.emplace_back("report_word", "Read MSR 0x150", reply.assigned ? hexWord(reply.word) : "outputs retained",
                               confirmed ? "ready" : "unconfirmed");
    // legacy_quirk z790_tvb_report_formats_unconfirmed_word: the report uses the low word without a status check.
    // legacy_quirk z790_tvb_report_vmax_sress_label: the fourth stream insertion spells the word "Sress".
    const char *const labels[] = {"Ring Downbin Disabled ", "TVB Clipping Disabled ", "TVB V Opt Disabled ",
                                  "TVB VMax Sress Disabled"};
    for (unsigned bit = 1; bit <= (rkl ? 3u : 4u); ++bit) {
        const std::string value = (word & (UINT32_C(1) << bit)) ? "1" : "0";
        result.fields.emplace_back("report_bit" + std::to_string(bit), labels[bit - 1], value, value);
    }
    result.detail = "Independent intel_report::refresh stream after Rd_Misc_Ratio";
}
} // namespace

void decodeR5Z790B(const Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides) {
    check(result.pciVendor == 0x8086 && capture_json::uint(inputs.at("pci_device"), 65535) == 0xa700 &&
          capture_json::equals(inputs.at("hedt_bdf"), Json::Number, "-1"), "Expected Z790 A700 non-HEDT capture");
    const bool wrapperOk = !inputs.has("wrapper_ok") || boolean(inputs.at("wrapper_ok"));
    const auto reads = getReplies(inputs.at("reads"));
    if (result.action == "tvb-write") decodeWrite(inputs, reads, result, overrides);
    else {
        check(result.action == "tvb-report" && (!overrides || overrides->empty()), "Unsupported Z790 TVB action or edit");
        decodeReport(inputs, reads, result, wrapperOk);
    }
}
} }
