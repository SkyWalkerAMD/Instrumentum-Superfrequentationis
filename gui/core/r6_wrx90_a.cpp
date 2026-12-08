// SPDX-License-Identifier: GPL-2.0-only
#include "r6_wrx90_a.h"
#include "board_panel.h"
#include "bounded_json.h"

#include <array>
#include <cstdint>
#include <iomanip>
#include <locale>
#include <map>
#include <sstream>
#include <string>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

std::string hexValue(unsigned value, unsigned digits) {
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << "0x" << std::uppercase << std::hex << std::setfill('0')
           << std::setw(static_cast<int>(digits)) << value;
    return stream.str();
}

void field(BoardPanelResult &panel, const char *key, const char *label,
           const std::string &source, const std::string &value) {
    panel.fields.emplace_back(std::string("tmc_peripherals_1405.") + key, label, source, value);
}

struct Timer {
    unsigned tcon, tmod, ie, sfr86, counter;
};

Timer timerInputs(const Json &input) {
    return {capture_json::uint(input.at("tcon"), 255), capture_json::uint(input.at("tmod"), 255),
            capture_json::uint(input.at("ie"), 255), capture_json::uint(input.at("sfr86"), 255),
            capture_json::uint(input.at("counter"), 65535)};
}

void timerFields(BoardPanelResult &panel, const Timer &before, const Timer &after) {
    field(panel, "tcon", "TCON", "SFR 0x88 from " + hexValue(before.tcon, 2), hexValue(after.tcon, 2));
    field(panel, "tmod", "TMOD", "SFR 0x89 from " + hexValue(before.tmod, 2), hexValue(after.tmod, 2));
    field(panel, "ie", "IE", "SFR 0xA8 from " + hexValue(before.ie, 2), hexValue(after.ie, 2));
    field(panel, "sfr86", "SFR 0x86", "From " + hexValue(before.sfr86, 2), hexValue(after.sfr86, 2));
    field(panel, "counter", "TH0 / TL0", "SFR 0x8C:0x8A from " + hexValue(before.counter, 4),
          hexValue(after.counter, 4));
}

void timerBorrow(const Json &input, BoardPanelResult &panel) {
    check(input.kind == Json::Object && input.members.size() == 7,
          "Expected Timer0 registers, counts and overflow_counter");
    const Timer before = timerInputs(input);
    const auto counts = capture_json::uint(input.at("counts"), 65535);
    const unsigned preload = (0x10000u - counts) & 0xffffu;
    const auto &overflow = input.at("overflow_counter");
    const bool returned = overflow.kind != Json::Null;
    Timer after = before;
    after.sfr86 |= 2;
    if (returned) {
        // legacy_quirk: wrx90e_tmc_timer_borrow_leaves_counter.
        // 0xD04A..0xD058 restores TCON, TMOD and IE from the saved bytes.
        // The sampled counter at TF0 is independent of its entry value.
        after.counter = capture_json::uint(overflow, 65535);
    } else {
        // No external timer increment has been injected at this first TF0 poll.
        after.counter = preload;
        after.tcon = (before.tcon & ~0x20u) | 0x10u;
        after.tmod = (before.tmod & 0xf0u) | 1u;
        after.ie &= ~2u;
    }
    field(panel, "timer_poll", "Timer0 delay", "CODE 0xD01D, JNB TF0 at 0xD047",
          returned ? "Returned" : "Awaiting TF0");
    field(panel, "preload", "Delay preload", "TH0:TL0 = -R6:R7 modulo 65536", hexValue(preload, 4));
    field(panel, "increments", "Increments to overflow", "16-bit mode 1, timer input frequency unverified",
          std::to_string(0x10000u - preload));
    timerFields(panel, before, after);
}

void saveMirror(unsigned word, const Json &inputs, BoardPanelResult &panel) {
    panel.tmcState.storedWord = static_cast<std::uint16_t>(word);
    if (panel.tmcState.gridRead && !inputs.has("tmc_grid_bytes")) {
        panel.tmcState.gridHighText = hexValue(word >> 8, 2);
        panel.tmcState.gridLowText = hexValue(word & 0xffu, 2);
    }
}

enum class GpioRoute { Runtime, Fallback, Untouched };

void gpioFields(const Json &group, GpioRoute route, BoardPanelResult &panel) {
    check(group.kind == Json::Array && group.items.size() == 8,
          "Expected the eight captured GPIO bytes for selector 0x25");
    // 0xE034 applies the CODE 0xE16B address/AND/OR triples via 0xADD8.
    // XDATA[0x34] has no matching triple. The package pin is unverified.
    const std::array<unsigned, 8> table{{0x20, 0, 0, 0, 0, 0, 0xdf, 0}};
    for (unsigned i = 0; i < table.size(); ++i) {
        const unsigned old = capture_json::uint(group.items[i], 255);
        unsigned updated = old;
        if (route == GpioRoute::Runtime && i != 3) updated = table[i];
        if (route == GpioRoute::Fallback && i == 0) updated |= 0x20u;
        const auto address = hexValue(4u + 16u * i, 2);
        panel.fields.emplace_back("tmc_peripherals_1405.gpio_" + address.substr(2),
                                  "Selector 0x25 GPIO group", "XDATA[" + address + "] from " + hexValue(old, 2),
                                  hexValue(updated, 2));
    }
}

void gpioInit(const Json &input, BoardPanelResult &panel) {
    check(input.kind == Json::Object && input.members.size() == 2, "Expected a GPIO route and eight register bytes");
    const auto &route = input.at("route");
    const bool runtime = capture_json::equals(route, Json::String, "runtime");
    check(runtime || capture_json::equals(route, Json::String, "fallback"), "Unknown 1405 GPIO route");
    gpioFields(input.at("gpio_group"), runtime ? GpioRoute::Runtime : GpioRoute::Fallback, panel);
}

void startup(const Json &input, const Json &inputs, BoardPanelResult &panel) {
    const bool hasGpio = input.has("gpio_group");
    const bool hasActive = input.has("active_word");
    check(input.kind == Json::Object && input.members.size() == 6u + (hasGpio ? 1u : 0u) + (hasActive ? 1u : 0u),
          "Expected startup mode and the five initial Timer0 registers");
    const unsigned modeByte = capture_json::uint(input.at("mode"), 255);
    const unsigned mode = modeByte & 0x7fu;
    const Timer before = timerInputs(input);
    Timer after = before;
    // 0x99EF clears EA. 0x99F1 calls 0xDCB4 before examining XDATA 0x1801.
    // The register rows project these calls and EA writes; unrelated callees
    // are outside the captured path. No whole-board boot timing is inferred.
    after.ie &= ~0x80u;
    after.sfr86 |= 2;
    if (mode < 2) {
        after.tcon = (before.tcon & ~0x20u) | 0x10u;
        after.tmod = (before.tmod & 0xf0u) | 1u;
        after.ie |= 0x82;
        after.counter = 0xf63b;
    }
    field(panel, "startup_mode", "Startup selector", "XDATA 0x1801 before dispatch", hexValue(modeByte, 2));
    field(panel, "startup_mode_after", "Stored selector", "Mode 1 clears XDATA 0x1801",
          hexValue(mode == 1 ? 0u : modeByte, 2));
    field(panel, "startup_timer", "Timer0 setup", "0x9A39 / 0x9AAD call 0xD154",
          mode < 2 ? "Called" : "Skipped");
    field(panel, "startup_slot", "Channel initialization", "0x9A3F calls 0xA661 on mode 0",
          mode == 0 ? "Called" : "Skipped");
    timerFields(panel, before, after);
    if (hasActive) {
        const auto old = capture_json::uint(input.at("active_word"), 65535);
        const auto value = mode == 0 ? 0x0150u : old;
        if (value != old) saveMirror(value, inputs, panel);
        field(panel, "startup_active", "Slot 5 active after startup", "XDATA 0x1052:0x1053", hexValue(value, 4));
        field(panel, "startup_request", "Slot 5 request after startup", "XDATA 0xF76E:0xF76F",
              hexValue(panel.tmcState.storedWord, 4));
    }
    if (hasGpio) gpioFields(input.at("gpio_group"), mode == 0 ? GpioRoute::Runtime : GpioRoute::Untouched, panel);
}

struct IndexedWriter {
    unsigned index, cache, lower, upper, active, queued, pending, flags, mirror;
    unsigned calls = 0, queueWrites = 0;
    const char *decision = "No low-byte dispatch";

    IndexedWriter(const Json &input, unsigned selector, unsigned request)
        : index(selector),
          cache(capture_json::uint(input.at("cache_word"), 65535)),
          lower(capture_json::uint(input.at("lower_word"), 65535)),
          upper(capture_json::uint(input.at("upper_word"), 65535)),
          active(capture_json::uint(input.at("active_word"), 65535)),
          queued(capture_json::uint(input.at("queued_word"), 65535)),
          pending(capture_json::uint(input.at("pending_mask"), 255)),
          flags(capture_json::uint(input.at("service_flags"), 255)), mirror(request) {}

    unsigned dispatch(unsigned raw, const Json *input) {
        // Bank 7 CODE 0x5C20 (MBEC file 0x1DC20). Lower indices delegate
        // to 0x24E5; only its explicit mock return is used in this projection.
        const bool reply = input && input->has("table_return");
        const bool gate = input && input->has("peer_device_flags");
        check((!reply || !gate) && (reply || gate) == (index < 0x24),
              "For lower indices supply either the callback reply or its F4D1 rejection flag");
        if (index < 0x24) {
            if (gate) check((capture_json::uint(input->at("peer_device_flags"), 255) & 0x40u) != 0u,
                            "The captured peer device requires a callback reply when enabled");
            const unsigned status = reply ? capture_json::uint(input->at("table_return"), 255) : 0u;
            decision = "Other indexed callback";
            if (status == 1) cache = raw;
            return status;
        }
        if (index > 0x24) {
            decision = "Unsupported index";
            return 0;
        }
        ++calls;
        if (raw < lower || raw > upper) {
            decision = "Outside raw bounds";
        } else if (raw == active) {
            decision = "Matches active word";
        } else {
            decision = "Queued";
            ++queueWrites;
            // 0xA722 mode 1 writes the target, pending bits and request mirror.
            // The separate 0x2033 service advances the active word.
            queued = mirror = raw;
            pending |= 0x20;
            flags |= 0x10;
        }
        // legacy_quirk: wrx90e_tmc_index24_cached_without_acceptance.
        // 0x5CB8..0x5CD8 writes the cache and returns one even when the
        // common slot writer has rejected the value or kept an older target.
        cache = raw;
        return 1;
    }
};

void indexedFields(const IndexedWriter &state, const Json &inputs, BoardPanelResult &panel,
                   const char *statusSource, bool hasStatus, unsigned status) {
    // The 8051 ADD A,ACC before adding the table base discards bit 7.
    const auto address = 0xf802u + ((2u * state.index) & 0xffu);
    field(panel, "index", "Indexed writer", "XDATA 0xF801 / R7", hexValue(state.index, 2));
    field(panel, "index_cache", "Indexed cache word", "Page 2 0x53/54, XDATA[" + hexValue(address, 4) + "]",
          hexValue(state.cache, 4));
    field(panel, "index_status", "Writer status", statusSource,
          hasStatus ? hexValue(status, 2) : "Unobserved");
    field(panel, "index_decision", "Slot 5 request", "Common CODE 0xA722, mode 1", state.decision);
    field(panel, "index_calls", "Slot 5 writer calls", "Bank 7 CODE 0x5CB5", std::to_string(state.calls));
    field(panel, "queue_writes", "Accepted changes", "XDATA 0xFDED:0xFDEE", std::to_string(state.queueWrites));
    field(panel, "active_word", "Slot 5 active", "XDATA 0x1052:0x1053", hexValue(state.active, 4));
    field(panel, "queued_word", "Slot 5 target", "XDATA 0xFDED:0xFDEE", hexValue(state.queued, 4));
    field(panel, "request_word", "Slot 5 request mirror", "Page 3 0x6E/6F, XDATA 0xF76E:0xF76F", hexValue(state.mirror, 4));
    field(panel, "pending_mask", "Pending channels", "XDATA 0xFDF3", hexValue(state.pending, 2));
    field(panel, "service_flags", "Service flags", "XDATA 0xF4D0", hexValue(state.flags, 2));
    saveMirror(state.mirror, inputs, panel);
}

void scheduled(const Json &input, const Json &inputs, BoardPanelResult &panel) {
    const bool hasPeerFlags = input.has("peer_device_flags");
    check(input.kind == Json::Object && input.members.size() == (hasPeerFlags ? 12u : 11u),
          "Expected the state-1 scheduler flags, dirty bytes, raw word and channel state");
    IndexedWriter state(input, 0x24, panel.tmcState.storedWord);
    const auto flags = capture_json::uint(input.at("schedule_flags"), 255);
    const auto dirty = capture_json::uint(input.at("dirty_slot_byte"), 255);
    const auto peer = capture_json::uint(input.at("dirty_peer_byte"), 255);
    const auto raw = capture_json::uint(input.at("raw"), 65535);
    const bool scan = (flags & 0x80u) != 0;
    const bool call = scan && (dirty & 0x10u) != 0;
    const auto peerFlags = hasPeerFlags ? capture_json::uint(input.at("peer_device_flags"), 255) : 0u;
    check(!scan || !(dirty & 0x0fu) || (peerFlags & 0x40u),
          "Pending peer entries require the captured F4D1 bit 6 rejection path");
    state.decision = "No slot 5 dispatch";
    const auto status = call ? state.dispatch(raw, nullptr) : 0u;
    field(panel, "schedule_flags", "State 1 scan request", "XDATA 0xF4D2, CODE 0x8603..0x8613",
          hexValue(scan ? flags & 0x7fu : flags, 2));
    field(panel, "dirty_slot_byte", "Dirty indices 32..36", "XDATA 0xF8A5, bank 7 CODE 0x5B65",
          hexValue(scan ? dirty & 0xe0u : dirty, 2));
    field(panel, "dirty_peer_byte", "Separate bitmap byte", "XDATA 0xF8A2", hexValue(peer, 2));
    indexedFields(state, inputs, panel, "R7 after slot 5 dispatch", call, status);
}

void indexedObservation(const Json &input, bool host, const Json &inputs, BoardPanelResult &panel) {
    const bool additionalCaches = host && input.has("cache_words");
    const bool initialStatus = host && input.has("fb67");
    const unsigned options = (input.has("table_return") ? 1u : 0u) + (input.has("peer_device_flags") ? 1u : 0u) +
                             (additionalCaches ? 1u : 0u) + (initialStatus ? 1u : 0u);
    check(input.kind == Json::Object && input.members.size() == 9u + options,
          "Expected an index, cache word, channel state and a raw request or host writes");
    IndexedWriter state(input, capture_json::uint(input.at("index"), 255), panel.tmcState.storedWord);
    unsigned status = initialStatus ? capture_json::uint(input.at("fb67"), 255) : 0u;
    bool hasStatus = initialStatus;
    if (host) {
        check(!input.has("table_return") && !input.has("peer_device_flags"),
              "Host callback inputs belong to the individual low-byte writes");
        std::map<unsigned, unsigned> caches{{state.index & 0x7fu, state.cache}};
        if (additionalCaches) {
            const auto &extra = input.at("cache_words");
            check(extra.kind == Json::Array, "Expected indexed cache words");
            for (const auto &entry : extra.items) {
                check(entry.kind == Json::Object && entry.members.size() == 2,
                      "Expected an index and word for each extra cache");
                const auto index = capture_json::uint(entry.at("index"), 255);
                const auto word = capture_json::uint(entry.at("word"), 65535);
                check(caches.emplace(index & 0x7fu, word).second, "Repeated physical cache word");
            }
        }
        const auto &writes = input.at("writes");
        check(writes.kind == Json::Array, "Expected ordered F8 indexed host byte writes");
        for (const auto &write : writes.items) {
            const bool callback = write.has("table_return") || write.has("peer_device_flags");
            check(write.kind == Json::Object && write.members.size() == (callback ? 3u : 2u),
                  "Expected host offset, byte and optional table callback return");
            const auto offset = capture_json::uint(write.at("offset"), 255);
            const auto byte = capture_json::uint(write.at("byte"), 255);
            check(offset == 0x50 || offset == 0x53 || offset == 0x54,
                  "Expected host byte offset 0x50, 0x53 or 0x54");
            if (offset == 0x50) {
                check(!callback, "The selector has no table callback");
                // 0x3440 -> 0x2553 -> bank 7 0x69B3. An invalid selector
                // leaves XDATA[0xF801] pointing at the previously selected entry.
                if (byte < 0x25) {
                    const auto next = caches.find(byte);
                    check(next != caches.end(), "Missing word for selected indexed cache");
                    state.index = byte;
                    state.cache = next->second;
                }
                continue;
            }
            if (offset == 0x53) {
                check(!callback, "A high-byte write does not invoke a table callback");
                state.cache = (byte << 8) | (state.cache & 0xffu);
                status = 1;
            } else {
                state.cache = (state.cache & 0xff00u) | byte;
                status = state.dispatch(state.cache, &write);
            }
            caches[state.index & 0x7fu] = state.cache;
            hasStatus = true;
        }
    } else {
        const auto raw = capture_json::uint(input.at("raw"), 65535);
        status = state.dispatch(raw, &input);
        hasStatus = true;
    }
    indexedFields(state, inputs, panel, host ? "XDATA 0xFB67" : "R7 after CODE 0x5C20", hasStatus, status);
}
}

void decodeWrx90TmcPeripherals1405(const capture_json::Json &inputs, BoardPanelResult &result) {
    check(result.board == "wrx90e" && result.action == "first-apply" && result.tmcState.available &&
          result.dmiProduct == "Pro WS WRX90E-SAGE SE",
          "The MBEC 1405 peripheral observation requires a Pro WS WRX90E-SAGE SE first-apply capture with ec_tmc");
    const auto &profile = inputs.at("tmc_peripherals_1405");
    check(profile.kind == Json::Object && profile.members.size() == 1,
          "Expected one MBEC 1405 peripheral observation");
    if (profile.has("timer_borrow")) timerBorrow(profile.at("timer_borrow"), result);
    else if (profile.has("startup")) startup(profile.at("startup"), inputs, result);
    else if (profile.has("gpio_init")) gpioInit(profile.at("gpio_init"), result);
    else if (profile.has("indexed_request")) indexedObservation(profile.at("indexed_request"), false, inputs, result);
    else if (profile.has("host_writes")) indexedObservation(profile.at("host_writes"), true, inputs, result);
    else if (profile.has("scheduled_index24")) scheduled(profile.at("scheduled_index24"), inputs, result);
    else check(false, "Unknown MBEC 1405 peripheral observation");
}
} }
