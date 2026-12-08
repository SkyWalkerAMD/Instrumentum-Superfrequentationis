// SPDX-License-Identifier: GPL-2.0-only
#include "r4_wrx90_a.h"
#include "board_panel.h"
#include "bounded_json.h"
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
    check(profile.kind == Json::Object && profile.members.size() == (hasServiceCalls ? 7u : 6u),
          "Expected TMC slot 5 bounds, active and queued words, pending mask and service flags");
    const auto lower = uint(profile.at("lower_word"), 65535);
    const auto upper = uint(profile.at("upper_word"), 65535);
    auto active = uint(profile.at("active_word"), 65535);
    auto queued = uint(profile.at("queued_word"), 65535);
    auto pending = uint(profile.at("pending_mask"), 255);
    auto flags = uint(profile.at("service_flags"), 255);
    const unsigned calls = hasServiceCalls ? uint(profile.at("slot5_service_calls"),
                                                 std::numeric_limits<unsigned>::max()) : 0;
    // Servicing additional pending slots would also require their active and target words.
    check(!calls || !(pending & ~0x20u), "Isolated slot 5 service requires no pending peer slots");

    // The host Apply has already issued its high and low EC writes. The firmware's
    // bank-3 handler (0x8857) stores each accepted byte and dispatches only on 0x6f.
    // No panel refresh reads these cells before the separate EC grid is opened.
    auto &tmc = result.tmcState;
    const auto inputWord = tmc.storedWord;
    const char *decision = "No low-byte write accepted";
    if (tmc.requested && tmc.lowAccepted) {
        if (inputWord < lower || inputWord > upper) {
            // 0x898a -> 0x2d0b: both storage bytes revert to the active big-endian word.
            // legacy_quirk: the host still reports Applied! and its label remains 2400.
            tmc.storedWord = static_cast<std::uint16_t>(active);
            decision = "Outside bounds, restored active word";
            if (tmc.gridRead && !inputs.has("tmc_grid_bytes")) {
                tmc.gridHighText = hex(tmc.storedWord >> 8, 2);
                tmc.gridLowText = hex(tmc.storedWord & 255, 2);
            }
        } else if (inputWord == active) {
            // legacy_quirk: wrx90e_tmc_equal_active_keeps_pending_target. 0xa776 branches directly
            // to the return at 0xa7da, preserving an older target and its pending/service flags.
            decision = "Matches active word";
        } else {
            // MBEC-X690-0139 0xa722 mode 1, slot (0x6f - 0x65) / 2 = 5.
            queued = inputWord;
            pending |= 0x20;
            flags |= 0x10;
            decision = "Queued";
        }
    }

    // 0x2033 returns immediately on an empty bitmap, even if service flag 4 is set.
    // Otherwise each explicit call moves at most eight raw counts. Once slot 5 reaches
    // its target, subsequent calls leave it alone. No service call rewrites 3:6e/6f.
    if (calls && pending) {
        const unsigned distance = active < queued ? queued - active : active - queued;
        const unsigned travel = calls >= (distance + 7) / 8 ? distance : calls * 8;
        active = active < queued ? active + travel : active - travel;
        if (active == queued) {
            pending = 0;
            flags &= ~0x10u;
        }
    }

    result.fields.emplace_back("tmc_firmware_1405.slot5", "MBEC-X690-0139 TMC slot 5",
        "EC 3:6E/6F=" + hex(inputWord, 4) + " bounds=" + hex(lower, 4) + ".." + hex(upper, 4), decision);
    result.fields.emplace_back("tmc_firmware_1405.active", "TMC active raw count",
        "XRAM[0x1052:0x1053], physical scale unknown", hex(active, 4));
    result.fields.emplace_back("tmc_firmware_1405.queued", "TMC queued raw count",
        "XRAM[0xFDED:0xFDEE]", hex(queued, 4));
    result.fields.emplace_back("tmc_firmware_1405.pending", "Pending slots", "XRAM[0xFDF3]", hex(pending, 2));
    result.fields.emplace_back("tmc_firmware_1405.flags", "Service flags", "XRAM[0xF4D0]", hex(flags, 2));
}
} }
