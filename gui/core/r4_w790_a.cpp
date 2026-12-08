// SPDX-License-Identifier: GPL-2.0-only
#include "r4_w790_a.h"
#include "board_qt_integer.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

struct OcpChannel {
    const char *edit;
    const char *label;
    const char *caption;
    const char *acceptsWord;
};
constexpr OcpChannel channels[] = {
    {"lineEdit_22", "label_46", "FAON OCP", "accepts_faon_word"},
    {"lineEdit_23", "label_47", "EHV OCP", "accepts_ehv_word"}
};

std::string rawWord(unsigned page, unsigned value) {
    std::ostringstream raw;
    raw.imbue(std::locale::classic());
    raw << "0xbc/page" << page << "[0x46]=0x" << std::hex << std::setfill('0') << std::setw(4) << value;
    return raw.str();
}

std::array<bool, 2> pageSelectOutcomes(const Json &device, const char *name) {
    std::array<bool, 2> accepted{{true, true}};
    if (!device.has(name)) return accepted;
    const auto &values = device.at(name);
    check(values.kind == Json::Array && values.items.size() == accepted.size(),
          "Expected FAON and EHV page-select outcomes");
    for (unsigned i = 0; i < accepted.size(); ++i) {
        check(values.items[i].kind == Json::Boolean, "Expected a Boolean W790 OCP page-select outcome");
        accepted[i] = values.items[i].text == "true";
    }
    return accepted;
}

unsigned selectPage(unsigned requested, bool accepted, int &active) {
    // legacy_quirk w790_ocp_rejected_select_uses_prior_page: the four original
    // helpers still issue their word transfer if the page-select byte is discarded.
    if (accepted) active = static_cast<int>(requested);
    check(active >= 0, "A rejected first OCP page select requires the initial active page");
    return static_cast<unsigned>(active);
}

std::map<std::string, std::string> ocpEdits(
        const Json &captured, const std::map<std::string, std::string> *overrides) {
    check(captured.kind == Json::Object && captured.members.size() == 2, "Expected the two W790 OCP edits");
    std::map<std::string, std::string> edits;
    for (const auto &channel : channels) {
        const auto &text = captured.at(channel.edit);
        check(text.kind == Json::String, "Expected W790 OCP edit text");
        edits[channel.edit] = text.text;
    }
    if (overrides) for (const auto &entry : *overrides) {
        check(edits.count(entry.first) != 0, "Unknown W790 OCP edit control");
        edits[entry.first] = entry.second;
    }
    return edits;
}

void pollWordTransfer(const Json &polls, const OcpChannel &channel, bool writing, std::string &detail) {
    check(polls.kind == Json::Array && !polls.items.empty(), "Missing W790 OCP EC status read");
    unsigned index = 0, retries = 0;
    for (std::size_t i = 0; i < polls.items.size(); ++i) {
        const bool ready = (capture_json::uint(polls.items[i], 255) & 0x80) != 0;
        // legacy_quirk word_ready_on_poll_51_reissues: ready on poll 51 resubmits.
        // legacy_quirk word_timeout_uses_return_registers: 52 busy polls still
        // reach the two data registers on read. On write the helper returns.
        if (ready && index == 50) {
            ++retries;
            index = 0;
        } else if (ready || index == 51) {
            check(i + 1 == polls.items.size(), "Unexpected trailing W790 OCP EC status");
            if (!detail.empty()) detail += " ";
            detail += std::string(channel.caption) + (writing ? " write used " : " read used ") + std::to_string(i + 1) +
                " EC status poll(s), " + std::to_string(retries) + " resubmission(s), " +
                (ready ? "ready." : writing ? "still busy at return." : "still busy at data read.");
            return;
        } else {
            ++index;
        }
    }
    check(false, "Truncated W790 OCP EC status sequence");
}

unsigned readTransfer(const Json &transfer, const OcpChannel &channel, std::string &detail) {
    const auto &bytes = transfer.at("data_bytes");
    check(bytes.kind == Json::Array && bytes.items.size() == 2,
          "Expected both W790 OCP EC return bytes in register 4, 5 order");
    pollWordTransfer(transfer.at("status_reads"), channel, false, detail);
    return capture_json::uint(bytes.items[0], 255) | (capture_json::uint(bytes.items[1], 255) << 8);
}
}

std::map<std::string, std::string> decodeW790OcpAction(
        const std::string &action, const Json &inputs, BoardPanelResult &result,
        const std::map<std::string, std::string> *overrides) {
    const bool apply = action == "faon-ehv-ocp-apply";
    check(result.board == "w790" && (apply || action == "faon-ehv-ocp-refresh"), "Expected W790 OCP action");
    check(apply || (!overrides && !inputs.has("edits")), "OCP editing requires a W790 OCP Apply capture");
    const auto &device = inputs.at("device");
    check(capture_json::uint(device.at("address"), 255) == 0xbc && capture_json::uint(device.at("command"), 255) == 0x46,
          "Expected the W790 vrm1528 at 0xbc, command 0x46");
    const auto &initial = device.at("page_words");
    check(initial.kind == Json::Array && initial.items.size() == 2, "Expected W790 OCP page 0 and 1 words");
    std::array<unsigned, 2> words{{capture_json::uint(initial.items[0], 65535), capture_json::uint(initial.items[1], 65535)}};
    int active = device.has("initial_page") ? static_cast<int>(capture_json::uint(device.at("initial_page"), 1)) : -1;
    const auto writeSelect = pageSelectOutcomes(device, "write_page_select_accepts");
    const auto readSelect = pageSelectOutcomes(device, "read_page_select_accepts");
    const Json *reads = device.has("readbacks") ? &device.at("readbacks") : nullptr;
    check(!reads || (reads->kind == Json::Array && reads->items.size() == words.size()),
          "Expected W790 OCP page 0 and 1 readbacks");
    const Json *writes = device.has("write_status_reads") ? &device.at("write_status_reads") : nullptr;
    check(!writes || (apply && writes->kind == Json::Array && writes->items.size() == words.size()),
          "Expected W790 OCP Apply with page 0 and 1 write status sequences");

    result.panel = "w790_mb";
    std::map<std::string, std::string> edits;
    if (apply) edits = ocpEdits(inputs.at("edits"), overrides);
    for (unsigned page = 0; page < words.size(); ++page) {
        const auto &channel = channels[page];
        const Json *outcome = device.has(channel.acceptsWord) ? &device.at(channel.acceptsWord) : nullptr;
        check(!outcome || outcome->kind == Json::Boolean, "Expected a Boolean W790 OCP word write outcome");
        const Json *polls = writes && writes->items[page].kind != Json::Null ? &writes->items[page] : nullptr;
        if (!apply || edits.at(channel.edit).empty()) {
            check(!polls, "Unexpected W790 OCP write status for an empty edit");
            continue;
        }
        // legacy_quirk nonempty_invalid_edit_writes_zero: the slot discards the
        // QString conversion status. Both writers cap the resulting uint at 3071.
        const auto value = static_cast<unsigned>(boardQtEditNumber(edits.at(channel.edit), false));
        const unsigned word = std::min(value, 3071u);
        const unsigned selected = selectPage(page, writeSelect[page], active);
        if (polls) pollWordTransfer(*polls, channel, true, result.detail);
        const bool accepted = !outcome || outcome->text == "true";
        if (accepted) words[selected] = word;
        // Unlike the 0x28 legacy_quirk mixed_ehv_loadline_page, EHV OCP selects page 1 only.
        result.fields.emplace_back(channel.edit, std::string(channel.caption) + " write",
            "select[" + std::to_string(page) + (writeSelect[page] ? "] " : " rejected] ") + rawWord(selected, word),
            accepted ? "Accepted by simulation" : "Rejected by simulation");
    }
    // legacy_quirk applied_after_discard: the button displays Applied! even when
    // a word was refused or both edits were empty. The QLabel refresh follows it.
    if (apply) result.fields.emplace_back("pushButton_2", "Write", "", "Applied!");
    // w790_mb::refresh calls vrm1528::rd_ll on page 0 then rd_ll2 on page 1
    // (command 0x28) before rd_ocp1. These two selections succeed in this capture.
    active = 1;
    for (unsigned page = 0; page < words.size(); ++page) {
        const auto &channel = channels[page];
        const unsigned selected = selectPage(page, readSelect[page], active);
        const unsigned word = reads && reads->items[page].kind != Json::Null
            ? readTransfer(reads->items[page], channel, result.detail) : words[selected];
        const auto source = readSelect[page] ? rawWord(selected, word) :
            "select[" + std::to_string(page) + " rejected] " + rawWord(selected, word);
        result.fields.emplace_back(channel.label, channel.caption, source, std::to_string(word & 0xfff));
    }
    return edits;
}
} }
