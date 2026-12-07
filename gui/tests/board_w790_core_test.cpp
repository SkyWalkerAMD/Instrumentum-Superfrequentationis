// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"

#include <cassert>
#include <iostream>
#include <string>

using namespace octool::core;

namespace {
std::string capture(const std::string &action, const std::string &inputs,
                    unsigned vendor = 0x8086, bool gnr = false) {
    return "{\"schema\":1,\"board\":\"w790\",\"pci_vendor\":" + std::to_string(vendor) +
           ",\"gnr_sp\":" + (gnr ? "true" : "false") + ",\"action\":\"" + action +
           "\",\"inputs\":" + inputs + "}";
}

void label(const BoardPanelField &field, const char *control, const char *name,
           const char *raw, const char *display) {
    assert(field.control == control && field.label == name && field.visible);
    assert(field.raw == raw && field.display == display);
}

void rejected(const std::string &text) {
    const auto result = decodeBoardPanelCapture(text);
    assert(result.error && !result.detail.empty() && result.fields.empty());
}

void railReads() {
    // Original refresh replay: positive magnitude, negative magnitude, negative zero.
    const std::string replies = R"({"reads":[{"address":34,"command":1,"value":1},{"address":34,"command":2,"value":129},{"address":34,"command":3,"value":128}]})";
    const auto snapshot = decodeBoardPanelCapture(capture("rails-refresh", replies));
    assert(!snapshot.error && snapshot.panel == "w790_mb" && snapshot.fields.size() == 3);
    label(snapshot.fields[0], "label_13", "PCH_V082", "1", "830");
    label(snapshot.fields[1], "label_14", "PCH_V105", "129", "1040");
    label(snapshot.fields[2], "label_16", "VNN Main", "128", "1020");

    const std::string extremes = R"({"reads":[{"address":34,"command":1,"value":127},{"address":34,"command":2,"value":128},{"address":34,"command":3,"value":255}]})";
    const auto limits = decodeBoardPanelCapture(capture("rails-refresh", extremes));
    assert(!limits.error && limits.fields.size() == 3);
    label(limits.fields[0], "label_13", "PCH_V082", "127", "2090");
    label(limits.fields[1], "label_14", "PCH_V105", "128", "1050");
    label(limits.fields[2], "label_16", "VNN Main", "255", "-250");

    rejected(capture("rails-refresh", replies, 0x8086, true));
    rejected(capture("rails-refresh", replies, 0x1022));
    rejected(capture("rails-refresh", replies, 0x1002));
    assert(!decodeBoardPanelCapture(capture("rails-refresh", replies, 0x1234)).error);
}

void invalidReads() {
    const std::string prefix = R"({"reads":[{"address":34,"command":1,"value":0},{"address":34,"command":2,"value":0})";
    rejected(capture("rails-refresh", prefix + "]}"));
    for (const char *last : {
            R"({"address":32,"command":3,"value":0})",
            R"({"address":34,"command":2,"value":0})",
            R"({"address":34,"command":3,"value":null})",
            R"({"address":34,"command":3,"value":256})",
            R"({"address":34,"command":3,"value":1.1})",
            R"({"address":34,"command":3,"value":0,"error":5})"}) {
        rejected(capture("rails-refresh", prefix + "," + last + "]}"));
    }
    rejected(capture("unrecognized", "{}"));
}

void separateClockReads() {
    const std::string mixed = R"({"fd1":[8,0,0,0,99],"fd0":[8,0,0,0,100]})";
    const auto clocks = decodeBoardPanelCapture(capture("clocks-refresh", mixed));
    assert(!clocks.error && clocks.fields.size() == 2);
    assert(clocks.fields[0].control == "d1_5" && clocks.fields[0].label == "CLK1");
    assert(clocks.fields[1].control == "d1_6" && clocks.fields[1].label == "CLK0");
    assert(clocks.fields[0].display == "100.503" && clocks.fields[1].display == "99.5025");
    assert(clocks.fields[0].visible && clocks.fields[1].visible);

    const auto zero = decodeBoardPanelCapture(capture("clocks-refresh",
        R"({"fd1":[0,0,0,0,0],"fd0":[0,0,0,0,80]})"));
    assert(!zero.error && zero.fields.size() == 2);
    assert(zero.fields[0].display == "inf" && zero.fields[1].display == "125");
    const auto noProbe = decodeBoardPanelCapture(capture("clocks-refresh",
        R"({"fd1":[0,0,0,0,100],"fd0":[0,0,0,0,80],"responds_at_d2":false})"));
    assert(!noProbe.error && noProbe.fields.size() == 2);
    // The W790 constructor shows both fields. Only tr5_mb2 consults this probe.
    assert(noProbe.fields[0].visible && noProbe.fields[1].visible);
    rejected(capture("clocks-refresh", R"({"fd1":[0,0,0,0,80],"fd0":[0,0,0,0]})"));
}
}

int main() {
    railReads();
    invalidReads();
    separateClockReads();
    std::cout << "W790 simulated panel refresh tests passed\n";
}
