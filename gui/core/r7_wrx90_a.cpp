// SPDX-License-Identifier: GPL-2.0-only
#include "r7_wrx90_a.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "board_tr5.h"
#include "bounded_json.h"
#include <algorithm>
#include <array>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using Edits = std::map<std::string, std::string>;

std::string hex(unsigned value, unsigned digits) {
    const char alphabet[] = "0123456789ABCDEF";
    std::string text(digits + 2u, '0');
    text[1] = 'x';
    for (auto i = text.size(); i > 2; --i) {
        text[i - 1] = alphabet[value & 15u];
        value >>= 4;
    }
    return text;
}

void registerField(BoardPanelResult &r, const std::string &id, const std::string &label,
                   unsigned prior, unsigned value, unsigned digits) {
    r.fields.emplace_back(id, label, hex(prior, digits), hex(value, digits));
}

unsigned slotWord(const Json &value) {
    const unsigned raw = uint(value, 0x1ff);
    check(raw >= 0x120, "Expected a slot 5 count in the 1405 startup range 0x0120..0x01FF");
    return raw;
}

using GpioGroup = std::array<unsigned, 13>;

void readGpioPage(const Json &page, GpioGroup &group, std::size_t start, std::size_t count) {
    check(page.kind == Json::Array && page.items.size() == count,
          "Expected eight page-zero and five page-one register bytes for selector 0x25");
    for (std::size_t i = 0; i < count; ++i) group[start + i] = uint(page.items[i], 255);
}

std::string gpioAddress(unsigned index) {
    return hex(index < 8 ? 4u + 16u * index : 0x104u + 16u * (index - 8u), 4);
}

void gpioFields(const Json &inputs, bool tables, bool fallback, BoardPanelResult &r) {
    GpioGroup prior{};
    readGpioPage(inputs.at("page0"), prior, 0, 8);
    readGpioPage(inputs.at("page1"), prior, 8, 5);
    auto after = prior;
    std::string writes;
    if (tables) {
        // Order of the selected rows in CODE E16B (100 records), then E298 (56).
        // legacy_quirk: wrx90e_gpio_startup_replaces_listed_group_bytes.
        // Each listed record has identical AND and OR bytes. 0034 and 0114 have no row.
        struct Row { unsigned index, byte; };
        const Row rows[] = {{0,0x20}, {4,0}, {2,0}, {5,0}, {1,0}, {6,0xdf}, {7,0},
                            {8,1}, {10,1}, {11,0}, {12,1}};
        for (const auto &row : rows) {
            after[row.index] = row.byte;
            if (!writes.empty()) writes += " ";
            writes += gpioAddress(row.index);
        }
    } else if (fallback) {
        // 0340 reads the slot-5 selector from CODE 0A31 and calls 0D4F.
        after[0] |= 0x20;
        writes = gpioAddress(0);
    }
    r.fields.emplace_back("tmc_table0_writes", "First startup table register writes",
                          "CODE 0xE16B, XDATA base 0x0000", tables ? "100" : "0");
    r.fields.emplace_back("tmc_table1_writes", "Second startup table register writes",
                          "CODE 0xE298, XDATA base 0x0100", tables ? "56" : "0");
    r.fields.emplace_back("tmc_gpio_write_order", "Selector 0x25 group write order",
                          "XDATA addresses", writes.empty() ? "None" : writes);
    for (unsigned i = 0; i < prior.size(); ++i) {
        const auto address = gpioAddress(i);
        registerField(r, "tmc_gpio_" + address.substr(2), "Selector 0x25 XDATA " + address,
                      prior[i], after[i], 2);
    }
}

void startup(const Json &inputs, BoardPanelResult &r) {
    const auto &route = inputs.at("route");
    const bool fallback = capture_json::equals(route, Json::String, "boot-fallback");
    check(fallback || capture_json::equals(route, Json::String, "checked-entry"),
          "Expected a checked-entry or boot-fallback 1405 startup route");
    check(inputs.members.size() == (fallback ? 4u : 7u), "Unexpected 1405 startup capture members");
    if (fallback) {
        gpioFields(inputs, false, true, r);
        r.fields.emplace_back("tmc_startup_stop", "Boot fallback stop", "CODE", "0x03ED");
        r.detail = "Slot 5 selects 0x25 at CODE 0x0A31. Its physical pin assignment is unresolved.";
        return;
    }
    const unsigned mode = uint(inputs.at("mode"), 255);
    const unsigned group = mode & 0x7fu;
    const unsigned active = slotWord(inputs.at("active_word"));
    const auto &timer = inputs.at("timer_before");
    check(timer.kind == Json::Object && timer.members.size() == 5, "Expected the five initial Timer0 registers");
    const unsigned tcon = uint(timer.at("tcon"), 255), tmod = uint(timer.at("tmod"), 255);
    const unsigned ie = uint(timer.at("ie"), 255), sfr86 = uint(timer.at("sfr86"), 255);
    const unsigned counter = uint(timer.at("counter"), 65535);
    registerField(r, "tmc_startup_mode", "Startup selector at XDATA 0x1801", mode, group == 1 ? 0u : mode, 2);
    gpioFields(inputs, group == 0, false, r);
    // At 9A42 mode zero has called D154 and A661, with EA still clear. Mode one
    // reaches 9ABD with EA set. Other arms stop at 9AC0 before dispatch resumes.
    const bool setup = group < 2;
    const unsigned ieAtStop = group == 1 ? ie | 0x82u : (ie & 0x7fu) | (setup ? 2u : 0u);
    registerField(r, "tmc_timer_tcon", "Timer0 TCON", tcon, setup ? (tcon & 0xcfu) | 0x10u : tcon, 2);
    registerField(r, "tmc_timer_tmod", "Timer0 TMOD", tmod, setup ? (tmod & 0xf0u) | 1u : tmod, 2);
    registerField(r, "tmc_timer_ie", "Interrupt enables at the captured stop", ie, ieAtStop, 2);
    registerField(r, "tmc_timer_sfr86", "Timer setup SFR 0x86", sfr86, sfr86 | 2u, 2);
    registerField(r, "tmc_timer_counter", "Timer0 TH0 / TL0", counter, setup ? 0xf63bu : counter, 4);
    registerField(r, "tmc_slot_active", "Slot 5 active count", active, group == 0 ? 0x150u : active, 4);
    const char *stop = group == 0 ? "0x9A42" : group == 1 ? "0x9ABD" : "0x9AC0";
    r.fields.emplace_back("tmc_startup_stop", "Checked-image startup stop", "CODE", stop);
    r.detail = std::string("Checked-image entry 0x2030 through CODE ") + stop +
               ". Pin assignment and register-to-output conversion are unresolved.";
}

unsigned servicePhase(const Json &inputs) {
    const unsigned phase = uint(inputs.at("phase"), 3);
    check(phase == 1 || phase == 3, "The captured slot service enters Timer0 dispatch at phase 1 or 3");
    return phase;
}

struct Slot {
    unsigned active, queued, mirror, pending, flags;
};

void service(const Slot &before, unsigned phase, bool observeSlot4, BoardPanelResult &r) {
    Slot after = before;
    std::string writes;
    if (before.pending & 0x20u) {
        if (before.active < before.queued)
            after.active += std::min(8u, before.queued - before.active);
        else
            after.active -= std::min(8u, before.active - before.queued);
        // legacy_quirk: wrx90e_tmc_service_clears_pending_before_active_pair.
        // 20DA clears a settled bit before A5F9 and 20E5 store high and low,
        // even if active already matched. All counts are in the fixed slot's raw range.
        if (after.active == before.queued) {
            after.pending &= ~0x20u;
            writes = "0xFDF3=" + hex(after.pending, 2) + " ";
        }
        writes += "0x1052=" + hex(after.active >> 8, 2) + " 0x1053=" + hex(after.active & 255u, 2);
        if (after.pending == 0) after.flags &= ~0x10u;
    }
    r.fields.emplace_back("tmc_irq_phase", "Timer0 service phase", "XDATA 0xFE84", std::to_string(phase));
    r.fields.emplace_back("tmc_timer_reload", "Timer0 interrupt reload", "TH0 / TL0", "0xF63B");
    r.fields.emplace_back("tmc_overflow_counts", "Timer increments from reload to overflow", "16-bit mode 1", "2501");
    r.fields.emplace_back("tmc_event_latch", "Event 1 before IRQ / after IRQ / at dispatch",
                          "XDATA 0xF900", "0x00 / 0x02 / 0x00");
    if (observeSlot4) {
        // In the standalone service capture the companion starts at 0140 with
        // 0150 queued. It is visited before slot 5 and stays pending after one step.
        registerField(r, "tmc_slot4_active", "Companion slot 4 active count",
                      0x140, (before.pending & 0x10u) ? 0x148u : 0x140u, 4);
    }
    r.fields.emplace_back("tmc_service_writes", "Slot 5 service writes in order",
                          "CODE 0x20DA / 0xA5F9 / 0x20E5", writes.empty() ? "None" : writes);
    registerField(r, "tmc_slot_active", "Slot 5 active count", before.active, after.active, 4);
    registerField(r, "tmc_slot_target", "Slot 5 queued count", before.queued, after.queued, 4);
    registerField(r, "tmc_request_word", "Slot 5 request mirror", before.mirror, after.mirror, 4);
    registerField(r, "tmc_pending_mask", "Pending channels", before.pending, after.pending, 2);
    registerField(r, "tmc_service_flags", "Service flags", before.flags, after.flags, 2);
    r.detail = "One supplied Timer0 interrupt reached the slot service. The capture stops at CODE 0xDF3F.";
}

void pendingService(const Json &inputs, BoardPanelResult &r) {
    check(inputs.members.size() == 6, "Expected a phase, three slot 5 words and the captured slot 4 pending flag");
    const auto phase = servicePhase(inputs);
    const auto &peer = inputs.at("slot4_pending");
    check(peer.kind == Json::Boolean, "Expected a boolean slot 4 pending flag");
    const bool pending = peer.text == "true";
    const Slot state{slotWord(inputs.at("active_word")), slotWord(inputs.at("queued_word")),
                     slotWord(inputs.at("request_word")), pending ? 0x30u : 0x20u, 0x91};
    service(state, phase, true, r);
}

unsigned editNumber(const std::string &text) {
    const auto value = boardQtEditNumber(text, false);
    check(value >= 1800 && value <= 3199, "The 1405 Apply capture supports TMC edit integers 1800..3199");
    return static_cast<unsigned>(value);
}

void apply(const Json &inputs, BoardPanelResult &r, const Edits *overrides) {
    check(inputs.members.size() == 4, "Expected a captured edition, phase and TMC edit");
    const auto &edition = inputs.at("original_os"), &edit = inputs.at("lineEdit_17");
    const bool linuxEdition = capture_json::equals(edition, Json::String, "linux");
    check(linuxEdition || capture_json::equals(edition, Json::String, "windows"), "Unknown TMC Apply edition");
    check(edit.kind == Json::String, "Expected original TMC QLineEdit text");
    const auto phase = servicePhase(inputs);
    std::string text = edit.text;
    unsigned number = editNumber(text);
    if (overrides && !overrides->empty()) {
        check(overrides->size() == 1 && overrides->count("lineEdit_17"), "The captured TMC edit is lineEdit_17");
        text = overrides->at("lineEdit_17");
        number = editNumber(text);
    }
    // The fixed ELF and PE both divide by the original 6.25 literal and truncate
    // before the two writer ABI boundaries. Over this integer domain 4/25 is exact.
    const unsigned word = number * 4u / 25u;
    r.panelTextEdits.emplace_back("lineEdit_17", "TMC", text);
    r.fields.emplace_back("lineEdit_17", "TMC edit", text, std::to_string(number));
    r.fields.emplace_back("tmc_host_source", "Original TMC packing",
                          linuxEdition ? "ELF RVA 0x9CEB5C" : "PE RVA 0xCE6241", edition.text);
    // Complete-chain replay starts at 2030 in mode zero with 0171 active, then
    // stops at 9A42. The initial queue, pending byte and service flags are zero.
    registerField(r, "tmc_boot_active", "Slot 5 active after checked startup", 0x171, 0x150, 4);
    r.fields.emplace_back("tmc_host_high", "First host byte", "EC page 3 register 0x6E", hex(word >> 8, 2));
    r.fields.emplace_back("tmc_host_low", "Second host byte", "EC page 3 register 0x6F", hex(word & 255u, 2));
    r.fields.emplace_back("tmc_readback", "Independent request readback", "EC page 3 registers 0x6E / 0x6F", hex(word, 4));
    const bool queued = word != 0x150u;
    const Slot state{0x150, queued ? word : 0u, word, queued ? 0x20u : 0u, queued ? 0x10u : 0u};
    service(state, phase, false, r);
}
}

void decodeR7Wrx90A(const Json &inputs, BoardPanelResult &r, const Edits *overrides) {
    check(r.board == "wrx90e" && r.dmiProduct == "Pro WS WRX90E-SAGE SE" &&
          matchTr5Board(r.pciVendor, r.dmiProduct) == Tr5Board::Wrx90e,
          "This 1405 capture requires the Pro WS WRX90E-SAGE SE and its AMD vendor selector");
    check(capture_json::equals(inputs.at("firmware"), Json::String, "MBEC-X690-0139"),
          "Expected the WRX90E 1405 MBEC-X690-0139 image");
    r.panel = "tr5_mb2";
    if (r.action == "tmc-slot5-apply-1405") {
        apply(inputs, r, overrides);
        return;
    }
    check(!overrides, "The captured startup and pending-service observations are read-only");
    if (r.action == "tmc-startup-1405") startup(inputs, r);
    else if (r.action == "tmc-slot5-service-1405") pendingService(inputs, r);
    else check(false, "Unknown WRX90E 1405 TMC observation");
}
} }
