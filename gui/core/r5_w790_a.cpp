// SPDX-License-Identifier: GPL-2.0-only
#include "r5_w790_a.h"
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
using Edits = std::map<std::string, std::string>;
struct Channel { const char *edit, *label, *name, *read; };
constexpr std::array<Channel, 2> channels{{
    {"lineEdit_14", "label_26", "VCore OCP", "vcore_ocp_read"},
    {"lineEdit_15", "label_27", "FIVRA OCP", "fivra_ocp_read"}
}};

const std::vector<Json> &pair(const Json &array) {
    check(array.kind == Json::Array && array.items.size() == 2, "Expected two W790 OCP channel entries");
    return array.items;
}

std::array<bool, 2> accepts(const Json &device, const char *key) {
    std::array<bool, 2> flags{{true, true}};
    if (device.has(key)) {
        const auto &values = pair(device.at(key));
        for (std::size_t i = 0; i < flags.size(); ++i) {
            check(values[i].kind == Json::Boolean, "Expected a Boolean W790 bus outcome");
            flags[i] = values[i].text == "true";
        }
    }
    return flags;
}

Edits texts(const Json &object, bool labels) {
    check(object.kind == Json::Object && object.members.size() == channels.size(), "Expected two W790 control texts");
    Edits result;
    for (const auto &channel : channels) {
        const char *key = labels ? channel.label : channel.edit;
        const Json &value = object.at(key);
        check(value.kind == Json::String, "Expected W790 control text");
        result.emplace(key, value.text);
    }
    return result;
}

std::string location(unsigned page, unsigned word) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0xbe/page" << page << "[0x46]=0x" << std::hex << std::setw(4) << std::setfill('0') << word;
    return out.str();
}

std::string selector(unsigned requested, bool accepted) {
    return "select[" + std::to_string(requested) + (accepted ? "] " : " rejected] ");
}

struct WordRead {
    unsigned word = 0, lowBank = 0, highBank = 0;
    unsigned submissions = 1, polls = 0, selections = 0;
    bool ready = false, reachedData = false, returned = false;
};

// A status trace ending before the instruction reaches the payload is a
// bounded observation. Neither the return value nor the next label exists yet.
void readStatus(const Json *samples, WordRead &read) {
    if (!samples) {
        read.ready = read.reachedData = true;
        read.polls = 1;
        return;
    }
    check(samples->kind == Json::Array, "Expected W790 EC status samples");
    unsigned index = 0;
    for (const auto &sample : samples->items) {
        check(!read.reachedData, "Unexpected status after the original W790 polling window");
        read.ready = (capture_json::uint(sample, 255) & 0x80u) != 0;
        ++read.polls;
        // legacy_quirk word_ready_on_poll_51_reissues; word_timeout_uses_return_registers.
        if (read.ready && index == 50) {
            ++read.submissions;
            index = 0;
        } else {
            read.reachedData = read.ready || index == 51;
            ++index;
        }
    }
}

WordRead transfer(const Json *capture, bool windows, unsigned backingWord) {
    unsigned alternateBank = 0, alternateWord = 0, missingHighBank = 256;
    std::string switchAfter;
    WordRead read;
    if (capture) {
        check(capture->kind == Json::Object, "Expected a W790 EC word observation");
        if (capture->has("switch_after")) {
            const auto &edge = capture->at("switch_after");
            check(edge.kind == Json::String && (edge.text == "ready" || edge.text == "low"),
                  "Expected a W790 EC bank switch after the final ready sample or low byte");
            switchAfter = edge.text;
            alternateBank = capture_json::uint(capture->at("alternate_bank"), 255);
            check(alternateBank != 0, "Expected an alternate EC bank other than zero");
            alternateWord = capture_json::uint(capture->at("alternate_word"), 65535);
        } else {
            check(!capture->has("alternate_bank") && !capture->has("alternate_word"), "Alternate EC bank needs an edge");
        }
        if (capture->has("missing_high_bank")) {
            missingHighBank = capture_json::uint(capture->at("missing_high_bank"), 255);
        }
    }
    readStatus(capture && capture->has("status_reads") ? &capture->at("status_reads") : nullptr, read);
    // Each submission writes three EC registers. ELF reselects bank zero for
    // each register, even for each separate status poll. PE selects once at entry.
    read.selections = windows ? 1u : read.submissions * 3u + read.polls;
    if (!read.reachedData) return read;
    check(switchAfter != "ready" || read.ready, "No final ready sample for the requested EC bank switch");
    // legacy_quirk w790_pe_ocp_read_reuses_ec_bank: PE RVA 0x28df58
    // selects bank 0 once. ELF 0x3a42f0 / 0x3a42ff select it for both bytes.
    read.lowBank = windows && switchAfter == "ready" ? alternateBank : 0u;
    read.highBank = windows && !switchAfter.empty() ? alternateBank : 0u;
    if (!windows) read.selections += 2;
    if (read.highBank == missingHighBank) return read;
    const unsigned low = read.lowBank ? alternateWord : backingWord;
    const unsigned high = read.highBank ? alternateWord : backingWord;
    read.word = (low & 0xffu) | (high & 0xff00u);
    read.returned = true;
    return read;
}

std::string transferEvidence(unsigned page, const WordRead &read) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0xbe/page" << page << " command=0x46 submissions=" << read.submissions << " polls=" << read.polls
        << " bank_selects=" << read.selections;
    if (read.reachedData) out << " EC[bank " << read.lowBank << ",4] EC[bank " << read.highBank << ",5]";
    return out.str();
}
}

bool readW790VcoreFivraOcp(const Json *observation, bool windows, unsigned channel, unsigned actualPage,
                           unsigned backingWord, unsigned &word, BoardPanelResult &result, bool selectAccepted) {
    check(channel < channels.size() && actualPage < 2 && backingWord <= 65535, "Invalid W790 OCP read");
    const auto &control = channels[channel];
    const auto read = transfer(observation, windows, backingWord);
    result.fields.emplace_back(control.read, std::string(control.name) + " EC word",
                               selector(channel, selectAccepted) + transferEvidence(actualPage, read),
                               read.returned ? std::to_string(read.word) :
                               read.reachedData ? "High byte unavailable" : "Awaiting EC status");
    if (read.returned) word = read.word;
    return read.returned;
}

Edits decodeW790VcoreFivraOcp(const std::string &action, const Json &inputs, BoardPanelResult &result,
                              const Edits *overrides) {
    const bool apply = action == "vcore-fivra-ocp-apply";
    check(result.board == "w790" && (apply || action == "vcore-fivra-ocp-refresh"), "Expected W790 VCore/FIVRA OCP");
    check(apply || (!overrides && !inputs.has("edits")), "OCP edit requires a W790 Apply capture");
    const auto &source = inputs.at("source_build");
    check(source.kind == Json::String && (source.text == "linux-1506" || source.text == "windows-1506"),
          "Expected Linux or Windows OCTool 1.5.06");
    const auto &device = inputs.at("device");
    check(capture_json::uint(device.at("address"), 255) == 0xbe && capture_json::uint(device.at("command"), 255) == 0x46,
          "Expected W790 vrm152c at 0xbe, command 0x46");
    const auto &initial = pair(device.at("page_words"));
    std::array<unsigned, 2> words{{capture_json::uint(initial[0], 65535), capture_json::uint(initial[1], 65535)}};
    unsigned active = device.has("initial_page") ? capture_json::uint(device.at("initial_page"), 1) : 2u;
    const auto writeSelect = accepts(device, "write_page_select_accepts");
    const auto writeWord = accepts(device, "write_word_accepts");
    const auto loadlineSelect = accepts(device, "loadline_read_page_select_accepts");
    const auto readSelect = accepts(device, "read_page_select_accepts");
    const auto *reads = device.has("read_ports") ? &pair(device.at("read_ports")) : nullptr;
    const auto prior = inputs.has("prior_display") ? texts(inputs.at("prior_display"), true) : Edits{};
    Edits edits;
    result.panel = "w790_mb";
    if (apply) {
        edits = texts(inputs.at("edits"), false);
        if (overrides) for (const auto &entry : *overrides) {
            check(edits.count(entry.first) != 0, "Unknown W790 VCore/FIVRA OCP edit");
            edits[entry.first] = entry.second;
        }
        for (unsigned page = 0; page < channels.size(); ++page) {
            const auto &channel = channels[page];
            const auto &text = edits.at(channel.edit);
            if (text.empty()) continue;
            // legacy_quirk nonempty_invalid_edit_writes_zero: both originals discard the Qt conversion status.
            const unsigned word = std::min(3071u, static_cast<unsigned>(boardQtEditNumber(text, false)));
            // legacy_quirk w790_ocp_rejected_select_uses_prior_page: the word command is still issued.
            if (writeSelect[page]) active = page;
            check(active < 2, "Discarded W790 selector requires the previous OCP device page");
            if (writeWord[page]) words[active] = word;
            result.fields.emplace_back(channel.edit, std::string(channel.name) + " write",
                                       selector(page, writeSelect[page]) + location(active, word),
                                       writeWord[page] ? "Accepted by simulation" : "Rejected by simulation");
        }
        // legacy_quirk applied_after_discard: w790_mb notifies before attempting its subsequent full refresh.
        result.fields.emplace_back("pushButton_2", "Write", "", "Applied!");
    }
    // Both 0xbe load-line readers select page 0 (ELF 0x3b740d / 0x3b74ad,
    // PE 0x438458 / 0x436d38). Their independent EC reads use different level tables.
    if (loadlineSelect[0] || loadlineSelect[1]) active = 0;
    std::vector<BoardPanelField> labels;
    for (unsigned page = 0; page < channels.size(); ++page) {
        const auto &channel = channels[page];
        if (readSelect[page]) active = page;
        check(active < 2, "Discarded W790 selector requires the previous OCP device page");
        const auto *observation = reads && (*reads)[page].kind != Json::Null ? &(*reads)[page] : nullptr;
        unsigned word = 0;
        if (!readW790VcoreFivraOcp(observation, source.text == "windows-1506", page, active,
                                   words[active], word, result, readSelect[page])) {
            // All four OCP values are read before the first OCP QLabel::setText.
            for (const auto &old : channels) if (!prior.empty())
                result.fields.emplace_back(old.label, old.name, "Prior display retained", prior.at(old.label));
            result.detail = std::string("Capture ended during ") + channel.name + " read, before either OCP label update.";
            return edits;
        }
        labels.emplace_back(channel.label, channel.name, location(active, word), std::to_string(word & 0xfffu));
    }
    // The remaining controls in this two-rail projection complete before these
    // labels are published. A short read above leaves both old texts visible.
    result.fields.insert(result.fields.end(), labels.begin(), labels.end());
    return edits;
}
} }
