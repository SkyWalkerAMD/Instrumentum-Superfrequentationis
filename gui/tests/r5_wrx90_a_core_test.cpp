// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include <algorithm>
#include <cassert>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>

using namespace octool::core;

namespace {
struct State {
    unsigned lower = 0, upper = 65535, active = 0x100, queued = 0x111;
    unsigned pending = 0x20, flags = 0x80;
    std::string board = "wrx90e", product = "Pro WS WRX90E-SAGE SE";
    unsigned vendor = 0x1022;
    std::string edit, options;
};

std::string hexText(unsigned value, unsigned digits) {
    std::ostringstream text;
    text << "0x" << std::uppercase << std::hex << std::setfill('0') << std::setw(static_cast<int>(digits)) << value;
    return text.str();
}

std::string runtime(unsigned phase, unsigned latch, const std::string &events,
                    const std::string &init = "") {
    std::ostringstream out;
    out << R"({"phase":)" << phase << R"(,"event_latch":)" << latch << R"(,"events":[)" << events << ']';
    if (!init.empty()) out << R"(,"init_bytes":)" << init;
    return out.str() + '}';
}

const std::string initBytes = R"({"xdata_0004":72,"xdata_1050":160})";

std::string capture(const State &state, const std::string &observation, const std::string &profileSuffix = "") {
    std::ostringstream out;
    out << R"({"schema":1,"board":")" << state.board << R"(","pci_vendor":)" << state.vendor
        << R"(,"dmi_product":")" << state.product << R"(","action":"first-apply","inputs":{)"
        << R"("ec_selector0":[1,2,1,0,7],"enable_ec":{"58":49,"5c":255,"59":68,"5d":160},)"
        << R"("ec_tmc":[165,90],"edits":{"lineEdit_17":")" << state.edit << R"("},"checked":false,"tmc_grid_read":true)"
        << state.options << R"(,"tmc_firmware_1405":{"lower_word":)" << state.lower << R"(,"upper_word":)" << state.upper
        << R"(,"active_word":)" << state.active << R"(,"queued_word":)" << state.queued << R"(,"pending_mask":)"
        << state.pending << R"(,"service_flags":)" << state.flags << R"(,"runtime":)" << observation << profileSuffix << "}}}";
    return out.str();
}

BoardPanelResult observe(const State &state, const std::string &observation) {
    const auto result = decodeBoardPanelCapture(capture(state, observation));
    assert(!result.error && result.tmcState.available);
    return result;
}

const std::string &display(const BoardPanelResult &result, const std::string &suffix) {
    const std::string control = "tmc_firmware_1405." + suffix;
    const auto f = std::find_if(result.fields.begin(), result.fields.end(),
                                [&](const BoardPanelField &row) { return row.control == control; });
    assert(f != result.fields.end());
    return f->display;
}

void grid(const BoardPanelResult &result, unsigned stored, unsigned visible) {
    assert(result.tmcState.storedWord == stored && result.tmcState.gridRead);
    assert(result.tmcState.gridHighText == hexText(visible >> 8, 2));
    assert(result.tmcState.gridLowText == hexText(visible & 255, 2));
}

unsigned phaseCases() {
    // Feed every byte to the original phase switch. Masking before dispatch would
    // incorrectly service 0x05, 0xff and 124 more initial byte values.
    const State state;
    for (unsigned phase = 0; phase < 256; ++phase) {
        const bool calls = phase == 1 || phase == 3;
        const auto result = observe(state, runtime(phase, 0x42, R"("dispatch")"));
        assert(display(result, "phase") == hexText((phase + 1) & 3, 2));
        assert(display(result, "event_latch") == "0x40" && display(result, "dispatches") == "1");
        assert(display(result, "service_calls") == (calls ? "1" : "0"));
        assert(display(result, "active") == (calls ? "0x0108" : "0x0100"));
        assert(display(result, "pending") == "0x20" && display(result, "flags") == "0x80");
        grid(result, 0xa55a, 0xa55a);
    }
    return 256;
}

unsigned schedulerCases() {
    struct Step {
        const char *events;
        unsigned start, latch, end, remaining, irq, dispatches, calls, active;
    };
    const Step steps[] = {
        {"", 255, 0x83, 255, 0x83, 0, 0, 0, 0x100},
        {R"("dispatch","dispatch")", 3, 0x80, 3, 0x80, 0, 0, 0, 0x100},
        {R"("timer0","timer0")", 1, 0xf0, 1, 0xf2, 2, 0, 0, 0x100},
        {R"("timer0","timer0","dispatch","dispatch")", 1, 0x80, 2, 0x80, 2, 1, 1, 0x108},
        {R"("timer0","dispatch","timer0","dispatch")", 3, 0x10, 1, 0x10, 2, 2, 1, 0x108},
        {R"("dispatch","timer0","dispatch","timer0","dispatch")", 3, 2, 2, 0, 2, 3, 2, 0x110},
        {R"("dispatch","timer0","dispatch","timer0","dispatch")", 4, 2, 3, 0, 2, 3, 1, 0x108},
        {R"("timer0","dispatch","timer0")", 255, 0x41, 0, 0x43, 2, 1, 0, 0x100}
    };
    for (const auto &step : steps) {
        const auto result = observe(State{}, runtime(step.start, step.latch, step.events));
        assert(display(result, "phase") == hexText(step.end, 2));
        assert(display(result, "event_latch") == hexText(step.remaining, 2));
        assert(display(result, "timer0_irqs") == std::to_string(step.irq));
        assert(display(result, "dispatches") == std::to_string(step.dispatches));
        assert(display(result, "service_calls") == std::to_string(step.calls));
        assert(display(result, "active") == hexText(step.active, 4));
    }
    State idle;
    idle.pending = 0;
    idle.flags = 0x10;
    auto result = observe(idle, runtime(1, 2, R"("dispatch")"));
    assert(display(result, "service_calls") == "1" && display(result, "flags") == "0x10");
    assert(display(result, "active") == "0x0100");
    idle.pending = 0x21;
    result = observe(idle, runtime(0, 2, R"("dispatch")"));
    assert(display(result, "service_calls") == "0" && display(result, "pending") == "0x21");
    return static_cast<unsigned>(sizeof(steps) / sizeof(steps[0])) + 2;
}

unsigned adjustCases() {
    struct Adjustment {
        bool up;
        unsigned lower, upper, active, delta, after;
        bool writes;
    };
    const Adjustment rows[] = {
        {false, 288, 511, 336, 0, 336, true}, {true, 288, 511, 336, 0, 336, true},
        {false, 288, 511, 288, 0, 288, false}, {true, 288, 511, 511, 0, 511, false},
        {false, 288, 511, 513, 65535, 288, true}, {true, 0, 65535, 65526, 65535, 65535, true},
        {false, 288, 511, 287, 65535, 287, false}, {true, 288, 511, 512, 65535, 512, false},
        {false, 288, 511, 300, 11, 289, true}, {true, 288, 511, 500, 10, 510, true},
        {false, 288, 511, 300, 12, 288, true}, {true, 288, 511, 500, 11, 511, true},
        {false, 288, 511, 300, 13, 288, true}, {true, 288, 511, 500, 12, 511, true},
        {false, 256, 128, 224, 32, 224, false}, {true, 256, 128, 224, 32, 224, false},
        {false, 0, 65535, 1, 65535, 0, true}, {true, 0, 65535, 0, 65535, 65535, true}
    };
    for (const auto &row : rows) {
        State state;
        state.lower = row.lower;
        state.upper = row.upper;
        state.active = row.active;
        const auto change = std::string(row.up ? R"({"increase":)" : R"({"decrease":)") + std::to_string(row.delta) + '}';
        const auto result = observe(state, runtime(7, 2, change));
        assert(display(result, "active") == hexText(row.after, 4));
        assert(display(result, "adjust_writes") == (row.writes ? "1" : "0"));
        assert(display(result, "phase") == "0x07" && display(result, "event_latch") == "0x02");
        assert(display(result, "queued") == "0x0111" && display(result, "pending") == "0x20");
        const unsigned stored = row.writes ? row.after : 0xa55a;
        grid(result, stored, stored);
    }
    return static_cast<unsigned>(sizeof(rows) / sizeof(rows[0]));
}

unsigned initializers() {
    struct Init {
        const char *events;
        unsigned active, finalActive, mirror, selector, pending;
        const char *bounds;
    };
    const Init rows[] = {
        {R"("init_output")", 0x149, 0x150, 0xa55a, 0x68, 0x20, "0x0000..0xFFFF"},
        {R"("load_defaults")", 0x149, 0x150, 0x150, 0x48, 0x20, "0x0120..0x01FF"},
        {R"("load_defaults")", 0x150, 0x150, 0xa55a, 0x48, 0x20, "0x0120..0x01FF"},
        {R"("init_output","load_defaults")", 0x149, 0x150, 0xa55a, 0x68, 0x20, "0x0120..0x01FF"},
        {R"("load_defaults","init_output")", 0x149, 0x150, 0x150, 0x68, 0x20, "0x0120..0x01FF"},
        {R"("init_output","load_defaults","dispatch")", 0x149, 0x155, 0xa55a, 0x68, 0, "0x0120..0x01FF"},
        {R"("load_defaults",{"increase":65535})", 0x150, 0x1ff, 0x1ff, 0x48, 0x20, "0x0120..0x01FF"},
        {R"("load_defaults",{"decrease":65535})", 0x149, 0x120, 0x120, 0x48, 0x20, "0x0120..0x01FF"}
    };
    for (const auto &row : rows) {
        State state;
        state.active = row.active;
        state.queued = 0x155;
        state.flags = 0x91;
        const auto result = observe(state, runtime(1, 2, row.events, initBytes));
        assert(display(result, "runtime_bounds") == row.bounds);
        assert(display(result, "selector_byte") == hexText(row.selector, 2));
        assert(display(result, "output_block") == "0xA1 0x05 " + hexText(row.finalActive >> 8, 2) + " " +
               hexText(row.finalActive & 255, 2) + " 0x01 0xFF");
        assert(display(result, "active") == hexText(row.finalActive, 4) && display(result, "queued") == "0x0155");
        assert(display(result, "pending") == hexText(row.pending, 2));
        assert(display(result, "flags") == (row.pending ? "0x91" : "0x81"));
        grid(result, row.mirror, row.mirror);
    }
    return static_cast<unsigned>(sizeof(rows) / sizeof(rows[0]));
}

unsigned hostAndGrid() {
    State state;
    state.edit = "2400";
    state.lower = 0x120;
    state.upper = 0x1ff;
    state.active = 0x150;
    state.queued = 0x1234;
    state.pending = 0;
    state.flags = 2;
    const auto trace = runtime(0, 0x80, R"("timer0","timer0","dispatch","dispatch","timer0","dispatch",{"increase":4},)"
        R"("timer0","dispatch","timer0","dispatch","timer0")");
    auto result = observe(state, trace);
    assert(display(result, "slot5") == "Queued" && display(result, "active") == "0x0164");
    assert(display(result, "queued") == "0x0180" && display(result, "flags") == "0x12");
    assert(display(result, "timer0_irqs") == "6" && display(result, "dispatches") == "4");
    assert(display(result, "service_calls") == "2" && display(result, "adjust_writes") == "1");
    assert(display(result, "event_latch") == "0x82");
    grid(result, 0x015c, 0x015c);
    state.options = R"(,"tmc_grid_bytes":[222,173])";
    result = observe(state, trace);
    grid(result, 0x015c, 0xdead);
    state.options = R"(,"tmc_grid_wait_at":112)";
    result = observe(state, trace);
    assert(!result.tmcState.gridRead && result.tmcState.gridHighText.empty() && result.tmcState.gridLowText.empty());
    assert(result.tmcState.storedWord == 0x015c);
    state.options = R"(,"reject_tmc_writes":[110,111])";
    result = observe(state, trace);
    assert(display(result, "slot5") == "No low-byte write accepted" && display(result, "active") == "0x0154");
    assert(display(result, "queued") == "0x1234" && display(result, "pending") == "0x00");
    grid(result, 0x0154, 0x0154);
    return 4;
}

void rejected(const std::string &json) {
    const auto result = decodeBoardPanelCapture(json);
    assert(result.error && result.fields.empty() && !result.tmcState.available);
}

unsigned invalidCaptures() {
    State state;
    const std::string bad[] = {
        "null", "[]", "{}", R"({"phase":1,"event_latch":0,"events":"timer0"})",
        runtime(256, 0, ""), runtime(0, 256, ""), runtime(0, 0, R"("timer1")"), runtime(0, 0, "null"),
        runtime(0, 0, "{}"), runtime(0, 0, R"({"increase":65536})"), runtime(0, 0, R"({"decrease":-1})"),
        runtime(0, 0, R"({"increase":1,"decrease":1})"), runtime(0, 0, R"({"decrease":0.1})"),
        runtime(0, 0, R"("load_defaults")"), runtime(0, 0, R"("init_output")"),
        runtime(0, 0, "", initBytes), runtime(0, 0, R"("init_output")", "{}"),
        runtime(0, 0, R"("init_output")", R"({"xdata_0004":0,"xdata_1050":256})")
    };
    for (const auto &value : bad) rejected(capture(state, value));
    const auto trace = runtime(1, 2, R"("dispatch")");
    rejected(capture(state, trace, R"(,"slot5_service_calls":0)"));
    state.pending = 0x21;
    rejected(capture(state, trace));
    state.pending = 0x20;
    state.vendor = 0x8086;
    rejected(capture(state, trace));
    state.vendor = 0x1022;
    state.board = "trx50";
    state.product = "Pro WS TRX50-SAGE WIFI";
    rejected(capture(state, trace));
    state.board = "wrx90e";
    for (const char *name : {"Pro WS WRX90EX-SAGE SE", "WRX90E / TRX50", "TRX50 / WRX90E", "Pro WS WRX90E-SAGE SE Rev 2"}) {
        state.product = name;
        rejected(capture(state, trace));
    }
    return static_cast<unsigned>(sizeof(bad) / sizeof(bad[0])) + 8;
}
}

int main() {
    const auto phase = phaseCases(), scheduler = schedulerCases(), adjustment = adjustCases();
    const auto init = initializers(), host = hostAndGrid(), invalid = invalidCaptures();
    std::cout << "WRX90E 1405 simulated captures: phase=" << phase << " scheduler=" << scheduler
              << " adjustment=" << adjustment << " init=" << init << " host_grid=" << host
              << " rejected=" << invalid << " total=" << phase + scheduler + adjustment + init + host + invalid << '\n';
}
