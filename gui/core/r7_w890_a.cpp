// SPDX-License-Identifier: GPL-2.0-only
#include "r7_w890_a.h"
#include "board_panel.h"
#include "bounded_json.h"
#include "r6_w890_b.h"
#include <algorithm>
#include <array>
#include <initializer_list>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;

void allowedKeys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected a W890 refresh capture object");
    for (const auto &member : object.members)
        check(std::find(allowed.begin(), allowed.end(), member.first) != allowed.end(),
              "Unknown W890 refresh capture member");
}

bool flag(const Json &input, const char *key) {
    if (!input.has(key)) return false;
    const auto &value = input.at(key);
    check(value.kind == Json::Boolean, "Expected a boolean W890 refresh option");
    return value.text == "true";
}

void field(BoardPanelResult &r, const char *control, const char *label, const std::string &value) {
    r.fields.emplace_back(control, label, value, value);
}

struct Voltage {
    const char *widget, *label;
    unsigned address, alternateAddress, page, gnrScale;
};

// w890_mb::refresh at ELF 0xa3e080 / PE 0xd66680. Each row is a separate getter.
// legacy_quirk w890_a4_b0_page0_gnr_vcore_half_page1: pages 0 and 1 at A4/B0 use different slopes.
constexpr std::array<Voltage, 6> voltages{{
    {"label_8",  "A0 page 0 voltage (mV)",    0xa0, 0xa0, 0, 10},
    {"label_9",  "A4/B0 page 1 voltage (mV)", 0xa4, 0xb0, 1, 10},
    {"label_10", "A4/B0 page 0 voltage (mV)", 0xa4, 0xb0, 0, 5},
    {"label_11", "A8/B4 page 0 voltage (mV)", 0xa8, 0xb4, 0, 10},
    {"label_12", "AC page 0 voltage (mV)",    0xac, 0xac, 0, 5},
    {"label_18", "AC page 1 voltage (mV)",    0xac, 0xac, 1, 5}
}};
constexpr std::array<const char *, 6> operations{{
    "write-ecram", "write-byte", "write-block", "read-block", "write-block", "write-ecram"
}};

std::array<unsigned, 4> block(const Json &event) {
    const auto &bytes = event.at("bytes");
    check(uint(event.at("length"), 4) == 4 && bytes.kind == Json::Array && bytes.items.size() == 4,
          "A normal W890 reply or selector contains exactly four bytes");
    return {{uint(bytes.items[0], 255), uint(bytes.items[1], 255),
             uint(bytes.items[2], 255), uint(bytes.items[3], 255)}};
}

void voltageEvent(const Json &event, std::size_t step, unsigned address, unsigned page, unsigned &word) {
    check(capture_json::equals(event.at("op"), Json::String, operations[step]),
          "Unexpected operation in the W890 voltage read sequence");
    if (step == 0 || step == 5) {
        check(event.members.size() == 4 && uint(event.at("bank"), 255) == 0 &&
              uint(event.at("index"), 255) == 4 && uint(event.at("value"), 255) == (step == 0 ? 0u : 2u),
              "Unexpected W890 voltage reader gate");
        return;
    }
    check(uint(event.at("address"), 255) == address, "W890 voltage target disagrees with the B4 probe");
    if (step == 1) {
        check(event.members.size() == 4 && uint(event.at("command"), 255) == 0 &&
              uint(event.at("value"), 255) == page, "Unexpected W890 voltage reader page");
        return;
    }
    check(event.members.size() == 5 && uint(event.at("command"), 255) == 0xcd,
          "Expected the fixed W890 voltage block command");
    const auto data = block(event);
    if (step == 3) word = data[2] | (data[3] << 8);
    else check(data == std::array<unsigned, 4>{{0, 0, 0, step == 2 ? 32u : 0u}},
               "Unexpected W890 voltage request or clear");
}

std::string joined(const std::array<unsigned, 6> &values, std::size_t count) {
    std::string s;
    for (std::size_t i = 0; i < count; ++i) {
        if (i) s += ',';
        s += std::to_string(values[i]);
    }
    return s;
}

void boardRefresh(const Json &input, BoardPanelResult &r) {
    allowedKeys(input, {"original_os", "b4_probe_status", "refresh_trace", "prior_labels",
                        "counterfactual_gnr_clear", "late_ocp_cut"});
    const auto &trace = input.at("refresh_trace");
    const auto &prior = input.at("prior_labels");
    const std::size_t total = voltages.size() * operations.size();
    check(trace.kind == Json::Array && trace.items.size() <= total, "Expected up to 36 W890 voltage events");
    check(prior.kind == Json::Object && prior.members.size() == voltages.size(),
          "Expected the six previous W890 voltage label texts");
    const bool alternate = (uint(input.at("b4_probe_status"), 255) & 31u) == 0;
    const bool gnr = !flag(input, "counterfactual_gnr_clear");
    const bool lateCut = flag(input, "late_ocp_cut");
    const std::size_t n = trace.items.size();
    check(!lateCut || n == total, "The final OCP getter follows all six W890 voltage getters");
    std::array<unsigned, 6> words{}, mv{};
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t row = i / operations.size();
        const auto &rail = voltages[row];
        voltageEvent(trace.items[i], i % operations.size(), alternate ? rail.alternateAddress : rail.address,
                     rail.page, words[row]);
    }
    const bool published = n == total && !lateCut;
    r.panel = "w890_mb";
    for (std::size_t i = 0; i < voltages.size(); ++i) {
        const auto &rail = voltages[i];
        const auto &previous = prior.at(rail.widget);
        check(previous.kind == Json::String, "Expected previous W890 label text");
        const unsigned code = words[i] & 0xfffu;
        mv[i] = code == 0 ? 0 : (code + 49u) * (gnr ? rail.gnrScale : 5u);
        r.fields.emplace_back(rail.widget, rail.label, published ? std::to_string(words[i]) : "",
                              published ? std::to_string(mv[i]) : previous.text);
    }
    const std::size_t returned = n / operations.size();
    const std::size_t step = n % operations.size();
    const std::string outcome = n < total ? std::string("before-") + operations[step] :
                                (lateCut ? "before-final-ocp" : "returned");
    field(r, "first_address", "A4/B0 controller after B4 probe", std::to_string(alternate ? 0xb0u : 0xa4u));
    field(r, "second_address", "A8/B4 controller after B4 probe", std::to_string(alternate ? 0xb4u : 0xa8u));
    field(r, "gnr_conversion", "GNR conversion flag", gnr ? "set" : "counterfactual clear");
    field(r, "observed_words", "Upper words of completed block replies", joined(words, returned + (step >= 4 ? 1u : 0u)));
    field(r, "returned_mv", "Voltage getters returned (mV)", joined(mv, returned));
    field(r, "voltage_transfers", "Completed voltage transfers", std::to_string(n));
    field(r, "later_getters_returned", "Subsequent load-line / OCP getters returned", n < total ? "0" : (lateCut ? "7" : "8"));
    field(r, "qt_setters", "Qt setters reached in the motherboard refresh", published ? "19" : "0");
    field(r, "ec_gate", "EC gate at the observation boundary", step == 0 ? "2" : "0");
    field(r, "refresh_outcome", "Refresh observation boundary", outcome);
    r.detail = published ? "Six motherboard voltage labels published after all getters returned."
                         : "The motherboard retained all six voltage labels at the end of the capture.";
}

void railRefresh(const Json &input, BoardPanelResult &r) {
    allowedKeys(input, {"original_os", "mode_reply_at_80", "refresh_modes", "refresh_trace", "prior_controls"});
    const unsigned mode = uint(input.at("mode_reply_at_80"), 255);
    const auto &trace = input.at("refresh_trace");
    check(trace.kind == Json::Array && trace.items.size() <= 76, "Expected up to 76 W890 rail-window events");
    for (const auto &event : trace.items)
        if (capture_json::equals(event.at("op"), Json::String, "read-block"))
            block(event);
    r.panel = "w890_vrm_module";
    unsigned gate = 2;
    std::size_t published = 0;
    const auto outcome = refreshW890RailWindow(input, mode, r, gate, published);
    const auto n = trace.items.size();
    const unsigned readers = 1u + unsigned(n >= 14) + unsigned(n >= 38) + unsigned(n >= 52);
    field(r, "rail_refresh_transfers", "Completed refresh transfers", std::to_string(n));
    field(r, "rail_readers_entered", "Controller readers entered", std::to_string(readers));
    field(r, "rail_published", "Refresh setters reached", std::to_string(published));
    field(r, "rail_gate_after_refresh", "EC gate at the observation boundary", std::to_string(gate));
    field(r, "rail_outcome", "Refresh result", outcome);
    r.detail = "Independent rail window published " + std::to_string(published) +
               " of 42 setter requests. Combo raw values are requested indices.";
}
}

void decodeR7W890A(const Json &input, BoardPanelResult &r, const std::map<std::string, std::string> *overrides) {
    check(r.pciVendor == 0x8086 && (!overrides || overrides->empty()), "Expected a read-only Intel W890 capture");
    const auto &os = input.at("original_os");
    check(capture_json::equals(os, Json::String, "windows") || capture_json::equals(os, Json::String, "linux"),
          "Expected the Windows or Linux W890 original");
    if (r.action == "board-vcore1-refresh") boardRefresh(input, r);
    else {
        check(r.action == "vrm-rail-refresh", "Unknown W890 read-only refresh action");
        railRefresh(input, r);
    }
    field(r, "original_os", "Original application edition", os.text);
}
} }
