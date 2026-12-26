// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <iostream>

using namespace octool::core;
namespace {
unsigned cases = 0;

std::string clockConfig(const std::string &options = {}, const std::string &c0 = "257") {
    return R"(,"clock_generator":{"initial_page":1,"pages":[)"
        R"({"page":1,"c0":1,"c2":2,"fd1":[0,0,0,0,100],"fd0":[0,0,0,0,50]},)"
        R"({"page":2,"c0":)" + c0 + R"(,"c2":3,"fd1":[],"fd0":[]}])" + options + "}";
}

BoardPanelResult capture(const std::string &inputs, const std::string &action = "constructor-probes",
                         const std::string &board = "wrx90e", unsigned vendor = 0x1022,
                         const std::string &dmi = "Pro WS WRX90E-SAGE SE") {
    ++cases;
    return decodeBoardPanelCapture("{\"schema\":1,\"board\":\"" + board + "\",\"pci_vendor\":" +
        std::to_string(vendor) + ",\"dmi_product\":\"" + dmi + "\",\"action\":\"" + action +
        "\",\"inputs\":" + inputs + "}");
}

BoardPanelResult probes(const std::string &statuses, const std::string &clock = {},
                        const std::string &action = "constructor-probes") {
    const auto result = capture("{\"probe_statuses\":" + statuses + clock + "}", action);
    assert(!result.error && result.panel == "tr5_mb2");
    return result;
}

std::size_t indexOf(const BoardPanelResult &result, const char *control, const char *label) {
    for (std::size_t i = 0; i < result.fields.size(); ++i)
        if (result.fields[i].control == control && result.fields[i].label == label) return i;
    return result.fields.size();
}

void expectProbe(const BoardPanelResult &result, const char *label, const char *address,
                 const std::string &statusRaw, const char *presence) {
    const auto first = indexOf(result, "is_device_ecsmb", label);
    assert(first + 5 <= result.fields.size());
    const std::string commands[] = {"EC[bank=0x00 reg=0x28]=0x00",
        std::string("EC[bank=0x00 reg=0x02]=") + address, "EC[bank=0x00 reg=0x03]=0x00",
        "EC[bank=0x00 reg=0x00]=0x07"};
    for (unsigned i = 0; i < 4; ++i) {
        const auto &write = result.fields[first + i];
        assert(write.control == "is_device_ecsmb" && write.label == label);
        assert(write.raw == commands[i] && write.display == "Write requested");
    }
    const auto &read = result.fields[first + 4];
    assert(read.control == "is_device_ecsmb" && read.label == label);
    assert(read.raw == "EC[bank=0x00 reg=0x01]" + statusRaw && read.display == presence);
}

void constructorOrder() {
    // WRX90E example: 0x81 hides CLK0, independent 0x00 selects alternate VRMs.
    const auto result = probes("[129,0]");
    assert(result.fields.size() == 14);
    expectProbe(result, "Probe 0xd2", "0xd2", "=0x81", "Absent");
    assert(result.fields[5].control == "label_45" && !result.fields[5].visible);
    assert(result.fields[6].control == "d1_6" && !result.fields[6].visible);
    expectProbe(result, "Probe 0x6c", "0x6c", "=0x00", "Present");
    assert(result.fields[12].raw == "this+0x30=1" && result.fields[12].display == "0xac, 0xb0");
    assert(result.fields[13].label == "Refresh" && result.fields[13].display == "Entered");

    const auto positive = probes("[32,129]", clockConfig());
    expectProbe(positive, "Probe 0xd2", "0xd2", "=0x20", "Present");
    expectProbe(positive, "Probe 0x6c", "0x6c", "=0x81", "Absent");
    const auto step = indexOf(positive, "D2", "step-c2");
    assert(step < indexOf(positive, "is_device_ecsmb", "Probe 0x6c"));
    assert(positive.fields[step].raw == "D2 page=0x02 reg=0xc2 request=0x0060");
    assert(positive.fields[positive.fields.size() - 2].display == "0x88, 0xa0");
    assert(indexOf(positive, "d1_5", "CLK1") == positive.fields.size());
}

void independentStatuses() {
    const std::array<unsigned, 8> accepted{{0, 32, 64, 96, 128, 160, 192, 224}};
    for (unsigned byte = 0; byte <= 255; ++byte) {
        const bool present = std::find(accepted.begin(), accepted.end(), byte) != accepted.end();
        const auto d2 = probes("[" + std::to_string(byte) + ",129]", clockConfig());
        assert(d2.fields[4].display == (present ? "Present" : "Absent"));
        assert((indexOf(d2, "label_45", "CLK0 caption") == d2.fields.size()) == present);
        assert((indexOf(d2, "D2", "step-page") < d2.fields.size()) == present);
        assert(d2.fields[d2.fields.size() - 2].display == "0x88, 0xa0");
        const auto sixC = probes("[129," + std::to_string(byte) + "]");
        assert(sixC.fields[4].display == "Absent");
        assert(sixC.fields[11].display == (present ? "Present" : "Absent"));
        assert(sixC.fields[12].display == (present ? "0xac, 0xb0" : "0x88, 0xa0"));
    }
}

void interruptedAndRejected() {
    const auto beforeD2 = probes("[]");
    expectProbe(beforeD2, "Probe 0xd2", "0xd2", "", "No returned byte");
    assert(beforeD2.fields.size() == 5);
    const auto afterHide = probes("[1]");
    assert(afterHide.fields.size() == 12 && !afterHide.fields[5].visible && !afterHide.fields[6].visible);
    expectProbe(afterHide, "Probe 0x6c", "0x6c", "", "No returned byte");
    const auto afterStep = probes("[0]", clockConfig());
    expectProbe(afterStep, "Probe 0x6c", "0x6c", "", "No returned byte");
    assert(indexOf(afterStep, "D2", "step-c2") < indexOf(afterStep, "is_device_ecsmb", "Probe 0x6c"));
    for (const auto *result : {&beforeD2, &afterHide, &afterStep}) {
        assert(indexOf(*result, "tr5_mb2", "Load-line device addresses") == result->fields.size());
        assert(indexOf(*result, "tr5_mb2", "Refresh") == result->fields.size());
    }
    const auto stepRead = probes("[128,0]", clockConfig(R"(,"wait":{"phase":"step","reg":192})"));
    assert(stepRead.fields.back().display == "Waiting for data");
    assert(indexOf(stepRead, "is_device_ecsmb", "Probe 0x6c") == stepRead.fields.size());
    for (const std::string bytes : {"[]", "[165]"}) {
        const auto shortWord = probes("[128,0]", clockConfig("", bytes));
        assert(shortWord.fields.back().label == "step-read-c0");
        assert(shortWord.fields.back().display == "Waiting for data");
        assert((shortWord.fields.back().raw.find("low=0xa5") != std::string::npos) == (bytes == "[165]"));
        assert(indexOf(shortWord, "is_device_ecsmb", "Probe 0x6c") == shortWord.fields.size());
    }
    const auto rejected = probes("[128,255]", clockConfig(R"(,"reject_writes":["step-c0","step-c2"])"));
    for (const auto *op : {"step-c0", "step-c2"}) {
        const auto pos = indexOf(rejected, "D2", op);
        assert(pos < indexOf(rejected, "is_device_ecsmb", "Probe 0x6c"));
        assert(rejected.fields[pos].display.find("Rejected by simulation") == 0);
    }
    expectProbe(rejected, "Probe 0x6c", "0x6c", "=0xff", "Absent");
    assert(rejected.fields.back().display == "Entered");

    const auto clocks = probes("[1,0]", clockConfig(), "clocks-init-refresh");
    const auto refresh = indexOf(clocks, "tr5_mb2", "Refresh");
    const auto clk1 = indexOf(clocks, "d1_5", "CLK1");
    assert(refresh < clk1 && clocks.fields[clk1].display == "100");
    assert(clocks.fields.back().control == "d1_6" && clocks.fields.back().display == "200");
    assert(!clocks.fields.back().visible);
}

void priorClockTexts() {
    const std::string prior = R"("prior_display":{"d1_5":"111.25","d1_6":"222.50"})";
    const std::string onlyTexts = ",\"clock_generator\":{" + prior + "}";
    const std::string device = clockConfig("," + prior);
    const auto unchanged = [](const BoardPanelResult &result, bool clk0Visible) {
        const auto clk1 = indexOf(result, "d1_5", "CLK1");
        const auto clk0 = indexOf(result, "d1_6", "CLK0");
        assert(clk1 < result.fields.size() && clk0 < result.fields.size());
        assert(result.fields[clk1].visible && result.fields[clk1].display == "111.25");
        assert(result.fields[clk0].visible == clk0Visible && result.fields[clk0].display == "222.50");
        const auto count = std::count_if(result.fields.begin(), result.fields.end(),
            [](const BoardPanelField &row) { return row.control == "d1_5" || row.control == "d1_6"; });
        assert(count == 2);
    };
    for (const std::string action : {"constructor-probes", "clocks-init-refresh"}) {
        for (const std::string status : {"[]", "[129]", "[128]"}) {
            // With no D2 reply, or a negative D2 reply and no 6c reply,
            // no simulated page is needed to keep the preexisting widget text.
            const auto result = probes(status, status == "[128]" ? device : onlyTexts, action);
            unchanged(result, status != "[129]");
            assert(indexOf(result, "tr5_mb2", "Refresh") == result.fields.size());
        }
    }
    for (const std::string status : {"[129,0]", "[128,0]"}) {
        const bool present = status == "[128,0]";
        const auto atRefresh = probes(status, present ? device : onlyTexts);
        unchanged(atRefresh, present);
        assert(indexOf(atRefresh, "tr5_mb2", "Refresh") < atRefresh.fields.size());
    }
    const auto updated = probes("[129,0]", device, "clocks-init-refresh");
    const auto hide = indexOf(updated, "d1_6", "CLK0");
    assert(updated.fields[hide].display == "222.50" && !updated.fields[hide].visible);
    assert(updated.fields.back().control == "d1_6" && updated.fields.back().display == "200");
    assert(!updated.fields.back().visible);
    const auto waiting = probes("[129,0]", clockConfig("," + prior +
        R"(,"wait":{"phase":"fd0","reg":224})"), "clocks-init-refresh");
    assert(waiting.fields[indexOf(waiting, "d1_5", "CLK1")].display == "100");
    const auto &retained = waiting.fields.at(waiting.fields.size() - 2);
    assert(retained.control == "d1_6" && retained.display == "222.50" && !retained.visible);
    const auto partial = probes("[]", R"(,"clock_generator":{"prior_display":{"d1_6":"old CLK0"}})");
    assert(partial.fields[indexOf(partial, "d1_5", "CLK1")].display.empty());
    assert(partial.fields[indexOf(partial, "d1_6", "CLK0")].display == "old CLK0");
}

void malformedInputs() {
    for (const auto *bad : {"{}", R"({"probe_statuses":0})", R"({"probe_statuses":[0,1,2]})",
              R"({"probe_statuses":[0,null]})", R"({"probe_statuses":[true]})", R"({"probe_statuses":[-1]})",
              R"({"probe_statuses":[256]})", R"({"probe_statuses":[0.5]})", R"({"probe_statuses":[128)",
              R"({"probe_statuses":[],"clock_generator":{"prior_display":{"d1_5":7}}})",
              R"({"probe_statuses":[129],"clock_generator":{"prior_display":{"wrong":"1"}}})",
              R"({"probe_statuses":[],"clock_generator":{"prior_display":[]}})"}) {
        const auto rejected = capture(bad);
        assert(rejected.error && rejected.fields.empty());
    }
}

void platformBoundaries() {
    const std::string inputs = R"({"probe_statuses":[129,0]})";
    const std::string action = "constructor-probes";
    const auto overlap = capture(inputs, action, "wrx90e", 0x1002, "TRX50 / WRX90E");
    const auto shared = capture(inputs, action, "trx50", 0x1022, "Pro WS TRX50-SAGE WIFI");
    assert(!overlap.error && !shared.error && shared.fields.size() == 14);
    assert(overlap.fields[12].display == shared.fields[12].display);
    for (const auto &bad : {capture(inputs, action, "wrx90e", 0x1022, "Pro WS TRX50-SAGE WIFI"),
                            capture(inputs, action, "trx50", 0x1002, "TRX50 / WRX90E"),
                            capture(inputs, action, "wrx90e", 0x8086, "WRX90E"),
                            capture(inputs, action, "wrx90e", 0x1022, "wrx90e")})
        assert(bad.error && bad.fields.empty());
}
}

int main() {
    constructorOrder();
    independentStatuses();
    interruptedAndRejected();
    priorClockTexts();
    malformedInputs();
    platformBoundaries();
    std::cout << cases << " WRX90E constructor probe simulations and capture checks passed\n";
}
