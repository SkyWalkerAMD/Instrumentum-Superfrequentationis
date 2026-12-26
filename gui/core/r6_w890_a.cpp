// SPDX-License-Identifier: GPL-2.0-only
#include "r6_w890_a.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <algorithm>
#include <array>
#include <initializer_list>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using Bytes = std::vector<unsigned>;

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected W890 Vcore2 object");
    for (const auto &member : object.members)
        check(std::find(allowed.begin(), allowed.end(), member.first) != allowed.end(),
              "Unknown W890 Vcore2 capture member");
}

const std::vector<Json> &pairItems(const Json &value) {
    check(value.kind == Json::Array && value.items.size() == 2, "Expected a W890 Vcore2 pair");
    return value.items;
}

bool flag(const Json &object, const char *key, bool fallback = false) {
    if (!object.has(key)) return fallback;
    const Json &value = object.at(key);
    check(value.kind == Json::Boolean, "Expected W890 Vcore2 boolean");
    return value.text == "true";
}

Bytes bytes(const Json &list) {
    check(list.kind == Json::Array, "Expected W890 Vcore2 byte array");
    Bytes values;
    values.reserve(list.items.size());
    for (const auto &item : list.items) values.push_back(uint(item, 255));
    return values;
}

struct Device {
    unsigned address, initialPage;
    bool selectionAccepted;
    std::string transport;
    std::array<Bytes, 2> pages;
    Bytes statuses;
};

Device device(const Json &input, unsigned expectedAddress, bool word21) {
    keys(input, {"address", "selected_page", "select_accepted", "transport", "pages", "statuses"});
    const auto &transport = input.at("transport");
    Device value{uint(input.at("address"), 255), uint(input.at("selected_page"), 1),
                 flag(input, "select_accepted", true), transport.text, {}, {}};
    check(value.address == expectedAddress, "Vcore2 target disagrees with the W890 motherboard probe");
    check(transport.kind == Json::String && (value.transport == "vector" || value.transport == "registers" ||
          value.transport == "unobserved"), "Unknown W890 Vcore2 reply source");
    check(!word21 || value.transport == "registers", "Counterfactual word 0x21 needs register observations");
    check(input.has("statuses") == (value.transport == "registers"), "Expected status bytes only for EC registers");
    check(input.has("pages") == (value.transport != "unobserved"), "Unexpected or missing W890 Vcore2 page bytes");
    if (input.has("pages")) {
        const auto &pages = pairItems(input.at("pages"));
        value.pages[0] = bytes(pages[0]);
        value.pages[1] = bytes(pages[1]);
    }
    if (input.has("statuses")) value.statuses = bytes(input.at("statuses"));
    return value;
}

void field(BoardPanelResult &r, const std::string &id, const std::string &label, const std::string &value) {
    r.fields.emplace_back(id, label, value, value);
}

struct Refresh {
    BoardPanelResult &result;
    std::string outcome;
    unsigned gate;
};

// Shared EC byte/word helpers at 0x3a55f0 and 0x3a4250 consume real status replies.
// Keep counters on a missing reply so a truncated capture retains its exact prefix.
bool readRegisters(Refresh &state, const Device &chip, const Bytes &data, bool word21,
                   const std::string &prefix) {
    unsigned launches = 1, delays = 0, lengthWrites = word21 ? 0u : 1u, busy = 0;
    std::size_t polls = 0;
    while (true) {
        if (polls == chip.statuses.size()) {
            state.outcome = "capture-ended-before-next-status";
            break;
        }
        const unsigned status = chip.statuses[polls++];
        // legacy_quirk w890_cd_block_ready_ignores_status_code: 0x3a56a1 only tests bit 7.
        if ((status & 128u) != 0) {
            // legacy_quirk w890_cd_block_ready_on_poll_51_reissues: ready after 50 delays restarts the command.
            if (busy != 50) break;
            ++launches;
            if (!word21) ++lengthWrites;
            busy = 0;
        } else {
            // legacy_quirk w890_cd_block_timeout_reads_four: after 52 not-ready replies execution reads EC DATA.
            if (busy == 51) break;
            ++busy;
            ++delays;
        }
    }
    std::string banks;
    if (state.outcome == "returned") {
        if (!word21) ++lengthWrites;
        const unsigned count = word21 ? 2u : 4u;
        for (unsigned i = 0; i < count; ++i) {
            if (i >= data.size()) {
                state.outcome = "capture-ended-before-ec-data-" + std::to_string(4u + i);
                break;
            }
            if (!banks.empty()) banks += " ";
            banks += std::to_string(4u + i);
        }
    }
    field(state.result, prefix + "launches", "EC commands issued", std::to_string(launches));
    field(state.result, prefix + "polls", "EC status reads", std::to_string(polls));
    field(state.result, prefix + "delays", "EC busy delays", std::to_string(delays));
    field(state.result, prefix + "length_writes", "EC register 0x24 writes", std::to_string(lengthWrites));
    field(state.result, prefix + "data_banks", "EC data registers observed", banks);
    return state.outcome == "returned";
}

bool readVoltage(Refresh &state, const Device &chip, const std::string &prefix, bool word21,
                 bool gnr, unsigned &value) {
    auto &r = state.result;
    field(r, prefix + "reader", "Vcore2 controller address", std::to_string(chip.address));
    state.gate = 0;
    field(r, prefix + "gate_stop", "EC gate before selection", "0");
    // legacy_quirk w890_b0_voltage_request_ignores_refused_page: 0x3cc164 proceeds with the old page.
    const unsigned page = chip.selectionAccepted ? 1u : chip.initialPage;
    r.fields.emplace_back(prefix + "select", "Page 1 selection / effective page",
                          chip.selectionAccepted ? "accepted" : "rejected", std::to_string(page));
    if (!word21) field(r, prefix + "cd_request", "Register 0xcd request", "00 00 00 20");
    field(r, prefix + "read", word21 ? "Word 0x21" : "Block 0xcd", chip.transport);
    if (chip.transport == "unobserved") {
        state.outcome = "capture-ended-before-vector";
        return false;
    }
    const Bytes &data = chip.pages[page];
    if (chip.transport == "registers" && !readRegisters(state, chip, data, word21, prefix)) return false;
    if (word21) {
        // Original constructor uses CD mode. Explicitly clearing this+0x209 selects this fixed factor.
        const unsigned word = data[0] | (data[1] << 8);
        value = (word * 125u) / 32u;
    } else {
        // legacy_quirk w890_vcore2_short_block_skips_clear_and_ec_restore: at(3) throws before either operation.
        if (data.size() < 4) {
            field(r, "range_index", "Failed reply index", "3");
            field(r, "range_length", "Returned vector length", std::to_string(data.size()));
            state.outcome = "vector-range-error";
            return false;
        }
        const unsigned code = (data[2] | (data[3] << 8)) & 0xfffu;
        const unsigned slope = (gnr && (chip.address == 0xa4 || chip.address == 0xb0)) ? 10u : 5u;
        value = code ? (code + 49u) * slope : 0u;
        field(r, prefix + "cd_clear", "Register 0xcd clear", "00 00 00 00");
    }
    state.gate = 2;
    field(r, prefix + "gate_start", "EC gate after reader", "2");
    field(r, prefix + "returned", "Value returned to w890_mb::refresh", std::to_string(value));
    return true;
}
}

void decodeR6W890A(const Json &input, BoardPanelResult &r, const std::map<std::string, std::string> *overrides) {
    check(r.action == "board-vcore2-refresh" && (!overrides || overrides->empty()), "Expected read-only W890 refresh");
    keys(input, {"b4_probe_status", "vout_modes", "devices", "prior_labels", "late_ocp_cut",
                 "counterfactual_gnr_clear", "counterfactual_word21"});
    const unsigned status = uint(input.at("b4_probe_status"), 255);
    const bool word21 = flag(input, "counterfactual_word21");
    const bool gnr = !flag(input, "counterfactual_gnr_clear");
    const bool lateCut = flag(input, "late_ocp_cut");
    const auto &prior = pairItems(input.at("prior_labels"));
    for (const auto &text : prior) check(text.kind == Json::String, "Expected prior W890 Vcore2 label text");
    const auto &captured = pairItems(input.at("devices"));
    const auto first = device(captured[0], (status & 31u) == 0 ? 0xb0u : 0xa4u, word21);
    const auto ac = device(captured[1], 0xacu, false);
    const auto &modes = pairItems(input.at("vout_modes"));
    r.panel = "w890_mb";
    field(r, "first_address", "A4/B0 address after B4 probe", std::to_string(first.address));
    field(r, "ac_address", "MC controller address", std::to_string(ac.address));
    field(r, "controller_mode", "First Vcore2 path", word21 ? "counterfactual word 0x21" : "constructor CD mode");
    field(r, "gnr_conversion", "GNR conversion flag", gnr ? "set" : "counterfactual clear");
    for (std::size_t i = 0; i < modes.size(); ++i) {
        const unsigned mode = uint(modes[i], 255);
        const std::string id = "vout_mode_" + std::to_string(i);
        field(r, id + "_format", "Constructor VOUT_MODE format", std::to_string(mode >> 5));
        field(r, id + "_exponent", "Constructor VOUT_MODE exponent", std::to_string(static_cast<int>(mode & 31u) - 32));
    }
    Refresh state{r, "returned", 2};
    std::array<unsigned, 2> values{{0, 0}};
    const bool readBoth = readVoltage(state, first, "first_", word21, gnr, values[0]) &&
                          readVoltage(state, ac, "ac_", false, gnr, values[1]);
    if (readBoth && lateCut) state.outcome = "capture-ended-before-final-ocp";
    const bool published = state.outcome == "returned";
    // w890_mb::refresh gathers the remaining getters before any of its 19 QLabel setters.
    // label_9 is the second setter (0xa3e2ac); label_18 is the sixth (0xa3e3d1).
    const char *labels[] = {"label_9", "label_18"};
    for (std::size_t i = 0; i < values.size(); ++i) {
        const std::string text = published ? std::to_string(values[i]) : "";
        r.fields.emplace_back(labels[i], i == 0 ? "A4/B0 Vcore2" : "AC Vcore2", text,
                              published ? text : prior[i].text);
    }
    field(r, "qt_setters", "Qt setters reached", published ? "19" : "0");
    field(r, "ec_gate", "EC bank 4 register 0 at capture boundary", std::to_string(state.gate));
    field(r, "outcome", "Refresh boundary", state.outcome);
    r.detail = published ? "Both Vcore2 labels were published after the last getter returned." :
                           "The refresh ended before Qt publication. Both labels retain the captured prior text.";
}
} }
