// SPDX-License-Identifier: GPL-2.0-only
#include "r4_wrx90_a.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>

namespace octool { namespace core {
namespace {
std::string hex(unsigned value, unsigned digits) {
    const char alphabet[] = "0123456789ABCDEF";
    std::string text(2 + digits, '0');
    text[1] = 'x';
    for (unsigned i = 0; i < digits; ++i) {
        text[digits + 1 - i] = alphabet[value & 15];
        value >>= 4;
    }
    return text;
}

struct TmcSlot5 {
    unsigned lower, upper, active, queued, pending, flags;

    void service(unsigned calls) {
        if (!calls || !pending) return;
        // 0x2033 visits all pending slots. Peer inputs must be known to model their completion.
        capture_json::check(!(pending & ~0x20u), "Isolated slot 5 service requires no pending peer slots");
        const unsigned distance = active < queued ? queued - active : active - queued;
        const unsigned travel = calls >= (distance + 7) / 8 ? distance : calls * 8;
        active = active < queued ? active + travel : active - travel;
        if (active == queued) {
            pending = 0;
            flags &= ~0x10u;
        }
    }
};

// Each event is placed after the host EC transactions and before an independent
// grid read. "dispatch" observes only entry 1 of 0xb0b8. Processing other entries
// would also execute their callbacks and is outside this slot-5 capture.
void observeRuntime(const capture_json::Json &runtime, TmcSlot5 &slot, BoardPanelResult &result) {
    using namespace capture_json;
    const bool hasInitBytes = runtime.has("init_bytes");
    check(runtime.kind == Json::Object && runtime.members.size() == (hasInitBytes ? 4u : 3u),
          "Expected TMC runtime phase, event_latch, events and optional init_bytes");
    unsigned phase = uint(runtime.at("phase"), 255);
    unsigned latch = uint(runtime.at("event_latch"), 255);
    unsigned selectorByte = 0, controlByte = 0;
    if (hasInitBytes) {
        const auto &bytes = runtime.at("init_bytes");
        check(bytes.kind == Json::Object && bytes.members.size() == 2,
              "Expected the two initial read-modify-write bytes at XDATA 0x0004 and 0x1050");
        selectorByte = uint(bytes.at("xdata_0004"), 255);
        controlByte = uint(bytes.at("xdata_1050"), 255);
    }
    const auto &events = runtime.at("events");
    check(events.kind == Json::Array, "Expected ordered TMC runtime events");
    unsigned interrupts = 0, dispatches = 0, calls = 0, adjustments = 0;
    bool initialized = false;
    for (const auto &event : events.items) {
        if (equals(event, Json::String, "timer0")) {
            // legacy_quirk: wrx90e_tmc_timer0_pending_bit_coalesces.
            // 0xdae6 reloads Timer 0 and sets one bit, regardless of earlier overflows.
            latch |= 2;
            ++interrupts;
        } else if (equals(event, Json::String, "dispatch")) {
            if (!(latch & 2)) continue;
            latch &= ~2u;
            ++dispatches;
            // 0xb2ea tests the original byte before INC and ANL #3. A corrupt
            // initial phase such as 0xff therefore skips the phase-3 handlers.
            if (phase == 1 || phase == 3) {
                ++calls;
                slot.service(1);
            }
            phase = (phase + 1) & 3;
        } else if (equals(event, Json::String, "init_output") || equals(event, Json::String, "load_defaults")) {
            check(hasInitBytes, "TMC initialization requires the preserved XDATA bytes");
            initialized = true;
            if (event.text == "init_output") {
                // Boot/recovery branch 0x0200 -> 0x0340..0x03ed. CODE[0x0a47]
                // selects slot 5. 0x0d4f maps selector 0x25 to XDATA[4].5.
                slot.active = 0x0150;
                selectorByte |= 0x20;
            } else {
                // Isolated slot-5 iteration of 0xa661, from the three CODE tables.
                slot.lower = 0x0120;
                slot.upper = 0x01ff;
                // legacy_quirk: wrx90e_tmc_init_equal_active_retains_request.
                // 0xa776 takes the equality return before refreshing the request mirror.
                if (slot.active != 0x0150) {
                    slot.active = 0x0150;
                    result.tmcState.storedWord = 0x0150;
                }
            }
            controlByte |= 1;
        } else {
            check(event.kind == Json::Object && event.members.size() == 1 &&
                  (event.has("increase") || event.has("decrease")), "Unknown TMC runtime event");
            const bool up = event.has("increase");
            const auto delta = uint(event.at(up ? "increase" : "decrease"), 65535);
            // Explicit calls to 0xb7a0 / 0xb3fe with R7=5. Neither helper consumes
            // the pending queue. Their presence in the image does not identify a board pin.
            if (up) {
                if (slot.active >= slot.upper) continue;
                slot.active += std::min(delta, slot.upper - slot.active);
            } else {
                if (slot.active <= slot.lower) continue;
                slot.active -= std::min(delta, slot.active - slot.lower);
            }
            result.tmcState.storedWord = static_cast<std::uint16_t>(slot.active);
            ++adjustments;
        }
    }
    check(!hasInitBytes || initialized, "Initial XDATA bytes require an initialization event");
    result.fields.emplace_back("tmc_firmware_1405.phase", "Scheduler phase", "XDATA[0xFE84]", hex(phase, 2));
    result.fields.emplace_back("tmc_firmware_1405.event_latch", "Pending events",
        "XDATA[0xF900], only event 1 dispatched", hex(latch, 2));
    result.fields.emplace_back("tmc_firmware_1405.timer0_irqs", "Timer 0 interrupts",
        "Mode 1 reload 0xF63B, 2501 timer increments to overflow", std::to_string(interrupts));
    result.fields.emplace_back("tmc_firmware_1405.dispatches", "Timer 0 events dispatched",
        "0xB0B8 entry 1 -> 0xB2EA", std::to_string(dispatches));
    result.fields.emplace_back("tmc_firmware_1405.service_calls", "Slot service calls",
        "0xDF3C -> 0x2033, phases 1 and 3", std::to_string(calls));
    result.fields.emplace_back("tmc_firmware_1405.adjust_writes", "Adjustments writing slot 5",
        "0xB3FE / 0xB7A0 write the request and active words", std::to_string(adjustments));
    if (initialized) {
        result.fields.emplace_back("tmc_firmware_1405.selector_byte", "Slot 5 selector byte",
            "XDATA[0x0004], physical signal unverified", hex(selectorByte, 2));
        result.fields.emplace_back("tmc_firmware_1405.output_block", "Slot 5 register block",
            "XDATA[0x1050..0x1055], physical transfer function unverified",
            hex(controlByte, 2) + " 0x05 " + hex(slot.active >> 8, 2) + " " +
            hex(slot.active & 255, 2) + " 0x01 0xFF");
        result.fields.emplace_back("tmc_firmware_1405.runtime_bounds", "Slot 5 raw bounds",
            "XDATA[0xF7AE:0xF7AF] / XDATA[0xF78E:0xF78F]", hex(slot.lower, 4) + ".." + hex(slot.upper, 4));
    }
}
}

void decodeWrx90TmcFirmware1405(const capture_json::Json &inputs, BoardPanelResult &result) {
    using namespace capture_json;
    check(result.board == "wrx90e" && result.action == "first-apply" && result.tmcState.available,
          "The 1405 TMC firmware profile requires a WRX90E first-apply capture with ec_tmc");
    // The host opens tr5_mb2 on a substring. The 1405 firmware sample identifies this exact product.
    check(result.dmiProduct == "Pro WS WRX90E-SAGE SE",
          "The 1405 TMC firmware sample is for Pro WS WRX90E-SAGE SE");
    const auto &profile = inputs.at("tmc_firmware_1405");
    const bool hasServiceCalls = profile.has("slot5_service_calls");
    const bool hasRuntime = profile.has("runtime");
    check(!(hasServiceCalls && hasRuntime), "Choose direct service calls or the ordered TMC runtime");
    check(profile.kind == Json::Object && profile.members.size() == (hasServiceCalls || hasRuntime ? 7u : 6u),
          "Expected TMC slot 5 bounds, active and queued words, pending mask and service flags");
    TmcSlot5 slot{uint(profile.at("lower_word"), 65535), uint(profile.at("upper_word"), 65535),
                  uint(profile.at("active_word"), 65535), uint(profile.at("queued_word"), 65535),
                  uint(profile.at("pending_mask"), 255), uint(profile.at("service_flags"), 255)};
    const unsigned calls = hasServiceCalls ? uint(profile.at("slot5_service_calls"),
                                                 std::numeric_limits<unsigned>::max()) : 0;
    // The host Apply has already issued its high and low EC writes. The firmware's
    // bank-3 handler (0x8857) stores each accepted byte and dispatches only on 0x6f.
    // No panel refresh reads these cells before the separate EC grid is opened.
    auto &tmc = result.tmcState;
    const auto inputWord = tmc.storedWord;
    const auto inputBounds = hex(slot.lower, 4) + ".." + hex(slot.upper, 4);
    const char *decision = "No low-byte write accepted";
    if (tmc.requested && tmc.lowAccepted) {
        if (inputWord < slot.lower || inputWord > slot.upper) {
            // 0x898a -> 0x2d0b: both storage bytes revert to the active big-endian word.
            // legacy_quirk: the host still reports Applied! and its label remains 2400.
            tmc.storedWord = static_cast<std::uint16_t>(slot.active);
            decision = "Outside bounds, restored active word";
        } else if (inputWord == slot.active) {
            // legacy_quirk: wrx90e_tmc_equal_active_keeps_pending_target. 0xa776 branches directly
            // to the return at 0xa7da, preserving an older target and its pending/service flags.
            decision = "Matches active word";
        } else {
            // MBEC-X690-0139 0xa722 mode 1, slot (0x6f - 0x65) / 2 = 5.
            slot.queued = inputWord;
            slot.pending |= 0x20;
            slot.flags |= 0x10;
            decision = "Queued";
        }
    }

    // 0x2033 returns immediately on an empty bitmap, even if service flag 4 is set.
    // Otherwise each explicit call moves at most eight raw counts. Once slot 5 reaches
    // its target, subsequent calls leave it alone. No service call rewrites 3:6e/6f.
    if (hasRuntime) observeRuntime(profile.at("runtime"), slot, result);
    else slot.service(calls);
    if (tmc.gridRead && !inputs.has("tmc_grid_bytes")) {
        tmc.gridHighText = hex(tmc.storedWord >> 8, 2);
        tmc.gridLowText = hex(tmc.storedWord & 255, 2);
    }

    result.fields.emplace_back("tmc_firmware_1405.slot5", "MBEC-X690-0139 TMC slot 5",
        "EC 3:6E/6F=" + hex(inputWord, 4) + " bounds=" + inputBounds, decision);
    result.fields.emplace_back("tmc_firmware_1405.active", "TMC active raw count",
        "XRAM[0x1052:0x1053], physical scale unknown", hex(slot.active, 4));
    result.fields.emplace_back("tmc_firmware_1405.queued", "TMC queued raw count",
        "XRAM[0xFDED:0xFDEE]", hex(slot.queued, 4));
    result.fields.emplace_back("tmc_firmware_1405.pending", "Pending slots", "XRAM[0xFDF3]", hex(slot.pending, 2));
    result.fields.emplace_back("tmc_firmware_1405.flags", "Service flags", "XRAM[0xF4D0]", hex(slot.flags, 2));
}
} }
