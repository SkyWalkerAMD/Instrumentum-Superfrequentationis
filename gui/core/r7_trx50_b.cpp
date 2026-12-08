// SPDX-License-Identifier: GPL-2.0-only
#include "r7_trx50_b.h"
#include "board_clock_generator.h"
#include "board_qt_integer.h"
#include "bounded_json.h"
#include "r5_trx50_a.h"
#include "tr5_first_apply.h"
#include <algorithm>
#include <array>
#include <initializer_list>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using Edits = std::map<std::string, std::string>;

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected a TR5 first Apply object");
    for (const auto &entry : object.members)
        check(std::find(allowed.begin(), allowed.end(), entry.first) != allowed.end(),
              "Unknown TR5 first Apply capture member");
}

bool flag(const Json &value) {
    check(value.kind == Json::Boolean, "Expected a TR5 probe or checkbox Boolean");
    return value.text == "true";
}

std::uint8_t byte(const Json &sample) { return static_cast<std::uint8_t>(uint(sample, 255)); }

std::int64_t millivolts(Json value) {
    check(value.kind == Json::Number, "Expected a signed scalar controller sample");
    if (!value.text.empty() && value.text.front() == '-') {
        value.text.erase(0, 1);
        return -static_cast<std::int64_t>(uint(value, 0x80000000u));
    }
    return uint(value, 0x7fffffffu);
}

struct Supply {
    const char *receiver, *type, *writeVoltage, *readVoltage, *writeOffset, *readOffset;
    std::string call(const char *method) const {
        return std::string(receiver) + " " + type + "::" + method;
    }
};

// The target indices are those of tr5FirstControls (Core0, SoC, Core1, Misc, MC).
std::array<Supply, 5> supplies(bool sixC) {
    const Supply primary{"primary-parent", "VRM_PARENT", "wr_vcore", "rd_vcore", "wr_offset", "rd_offset"};
    const Supply secondary{"secondary-parent", "VRM_PARENT", "wr_vcore", "rd_vcore", "wr_offset", "rd_offset"};
    // legacy_quirk tr5_fallback_6c_offset_write_read_methods_differ
    const Supply soc = sixC ? Supply{"vrm1928", "vrm1928", "wr_vcore", "rd_vcore", "wr_offset2", "rd_offset"}
                            : Supply{"primary-parent", "VRM_PARENT", "wr_vcore2", "rd_vcore2", "wr_offset2", "rd_offset2"};
    const Supply misc = sixC ? Supply{"third-parent", "VRM_PARENT", "wr_vcore", "rd_vcore", "wr_offset", "rd_offset2"}
                             : Supply{"secondary-parent", "VRM_PARENT", "wr_vcore2", "rd_vcore2", "wr_offset2", "rd_offset2"};
    const Supply mc{"vrm1928", "vrm1928", "wr_vcore2", "rd_vcore2", nullptr, nullptr};
    return {{primary, soc, secondary, misc, mc}};
}

struct Readings {
    ClockGeneratorFixture clocks;
    std::array<std::int64_t, 5> voltage;
    std::array<std::int64_t, 4> offset;
    explicit Readings(const Json &in) : clocks(parseClockGeneratorFixture(in)) {
        const auto &mv = in.at("voltage_mv"), &off = in.at("offset_mv");
        keys(mv, {"vcore0", "vsoc", "vcore1", "vddio", "mc"});
        keys(off, {"core0", "soc", "core1", "misc"});
        voltage = {{millivolts(mv.at("vcore0")), millivolts(mv.at("vsoc")), millivolts(mv.at("vcore1")),
                    millivolts(mv.at("vddio")), millivolts(mv.at("mc"))}};
        offset = {{millivolts(off.at("core0")), millivolts(off.at("soc")),
                   millivolts(off.at("core1")), millivolts(off.at("misc"))}};
    }
    void clocksTo(BoardPanelResult &out, bool d2, const std::string &prefix) const {
        const auto first = out.fields.size();
        appendBoardClockChannel(clocks, true, true, -1, out);
        appendBoardClockChannel(clocks, false, d2, -1, out);
        for (std::size_t i = first; i < out.fields.size(); ++i) out.fields[i].control = prefix + out.fields[i].control;
    }
};

struct FixedRails {
    std::uint8_t c1v0, pll;
};

FixedRails rails(const Json &in) {
    keys(in, {"c1v0", "pll"});
    return {byte(in.at("c1v0")), byte(in.at("pll"))};
}

int railMillivolts(std::uint8_t raw, int base, int step) {
    const int magnitude = raw & 127;
    return base + (raw & 128 ? -magnitude : magnitude) * step;
}

void publishRails(BoardPanelResult &out, const Readings &samples, const std::array<Supply, 5> &route,
                  FixedRails bytes, const std::string &prefix) {
    using Source = Tr5FirstSource;
    for (const auto &control : tr5FirstControls()) {
        std::string raw;
        std::int64_t display;
        const char *widget = control.readbackControl;
        const auto index = control.target;
        if (control.source == Source::Smb) {
            const bool pll = index == 2;
            const auto sample = pll ? bytes.pll : bytes.c1v0;
            raw = std::to_string(sample);
            display = pll ? railMillivolts(sample, 1800, 10) : railMillivolts(sample, 1000, 5);
        } else if (control.source == Source::Tmc) {
            raw = "constant";
            display = 2400;
        } else {
            const bool offset = control.source == Source::Offset;
            const auto &supply = route[index];
            const auto voltage = samples.voltage[index];
            display = offset ? samples.offset[index] : voltage;
            raw = supply.call(offset ? supply.readOffset : supply.readVoltage) + " = " + std::to_string(display);
            if (index <= 1) {
                const bool useVoltage = (voltage >= 751 && voltage <= 2299) || samples.offset[index] == 0;
                const bool showSample = offset ? !useVoltage : useVoltage;
                if (!showSample) display = 0;
            }
            // legacy_quirk tr5_fallback_core1_offset_overwrites_caption
            if (offset && index == 2) widget = "label_49";
        }
        out.fields.emplace_back(prefix + widget, control.label, raw, std::to_string(display));
    }
}

void publishEnable(BoardPanelResult &out, const std::string &prefix, std::uint8_t value) {
    out.fields.emplace_back(prefix + "checkBox", "Enable", std::to_string(value), value & 8 ? "true" : "false");
}

const char *transferField(const Tr5FirstEcTransfer &item) {
    if (item.smb) return item.reg == 1 ? "C1V0 byte" : "1.8VPLL byte";
    if (item.bank == 0) return "Rail access mode";
    if (item.bank == 3) return item.reg == 0x6e ? "TMC high byte" : "TMC low byte";
    switch (item.reg) {
    case 0x58: return "Enable 58";
    case 0x5c: return "Enable 5c";
    case 0x59: return "Enable 59";
    default: return "Enable 5d";
    }
}

void transfers(BoardPanelResult &out, const Tr5FirstApplyBus &bus, std::size_t begin, std::size_t end) {
    for (std::size_t i = begin; i < end; ++i) {
        const auto &entry = bus.transfers[i];
        out.fields.emplace_back("io_" + std::to_string(i), transferField(entry),
                                entry.write ? "write" : "read", std::to_string(entry.value));
    }
}

void apply(BoardPanelResult &out, Tr5FirstApplyBus &bus, const std::array<Supply, 5> &route,
           const Edits &edits) {
    using Source = Tr5FirstSource;
    const auto &controls = tr5FirstControls();
    // The fallback slot visits Vcore1 and MC Volt before the PLL editor.
    const unsigned order[] = {0,1,2,4,5,3,6,7,8,9,10,11};
    for (unsigned i : order) {
        const auto &control = controls[i];
        const auto &text = edits.at(control.control);
        if (text.empty()) continue;
        const bool offset = control.source == Source::Offset;
        const auto parsed = boardQtEditNumber(text, offset);
        const std::string id = std::string("request_") + control.control;
        if (control.blocker && !edits.at(control.blocker).empty()) {
            out.fields.emplace_back(id, control.label, std::string("blocked by ") + control.blocker, std::to_string(parsed));
            continue;
        }
        const auto before = bus.transfers.size();
        const auto value = static_cast<std::uint32_t>(parsed);
        if (control.source == Source::Smb) {
            const bool pll = control.target == 2;
            const unsigned base = pll ? 1800u : 1000u, step = pll ? 10u : 5u;
            // QString::toUInt is compared as a signed register, then the distance is divided unsigned.
            const bool above = value <= 0x7fffffffu && value >= base;
            const auto encoded = static_cast<std::uint8_t>(above ? (value - base) / step : ((base - value) / step) | 128u);
            if (pll) bus.write(0, 0x28, 0);
            bus.writeSmb(control.target, encoded);
            out.fields.emplace_back(id, control.label, text, std::to_string(encoded));
        } else if (control.source == Source::Tmc) {
            const auto word = static_cast<std::uint16_t>(std::uint64_t(value) * 4u / 25u);
            bus.write(3, 0x6e, static_cast<std::uint8_t>(word >> 8));
            bus.write(3, 0x6f, static_cast<std::uint8_t>(word));
            out.fields.emplace_back(id, control.label, text, std::to_string(word));
        } else {
            const auto &supply = route[control.target];
            const auto argument = !offset && value > 0x7fffffffu ? parsed - INT64_C(4294967296) : parsed;
            out.fields.emplace_back(id, control.label, supply.call(offset ? supply.writeOffset : supply.writeVoltage),
                                    std::to_string(argument));
        }
        transfers(out, bus, before, bus.transfers.size());
    }
}

void setEdit(Edits &edits, const std::string &name, const std::string &value) {
    const auto pos = edits.find(name);
    check(pos != edits.end() && value.size() <= BoardPanelCaptureMaxBytes, "Unknown or oversized TR5 first Apply edit");
    pos->second = value;
}
}

void decodeR7Trx50B(const Json &in, BoardPanelResult &out, const Edits *overrides) {
    keys(in, {"source", "tr5_bdf", "shimada", "probe_6c", "responds_at_d2", "opening", "before_apply",
              "readback", "edits", "checked"});
    check(out.action == "fallback-first-apply" && capture_json::equals(in.at("source"), Json::String, "linux"),
          "Expected the Linux tr5_mb first Apply capture");
    (void)flag(in.at("shimada"));
    checkTr5FallbackRoute(in, out, false);
    out.panel = "tr5_mb";
    const auto route = supplies(flag(in.at("probe_6c")));
    const bool d2 = flag(in.at("responds_at_d2"));
    const auto &opening = in.at("opening"), &device = in.at("before_apply"), &readback = in.at("readback");
    keys(opening, {"fd1", "fd0", "voltage_mv", "offset_mv", "rail_bytes", "enable_byte"});
    keys(readback, {"fd1", "fd0", "voltage_mv", "offset_mv", "enable_byte"});
    keys(device, {"rail_bytes", "tmc_word", "enable_ec"});
    const Readings initial(opening), sampled(readback);
    const auto initialRails = rails(opening.at("rail_bytes")), deviceRails = rails(device.at("rail_bytes"));
    const auto initialEnable = byte(opening.at("enable_byte"));
    const auto &ec = device.at("enable_ec");
    keys(ec, {"58", "5c", "59", "5d"});
    // The fallback shares only the two named rail bytes, TMC and Enable operations with tr5_mb2.
    Tr5FirstApplyBus bus({}, {{byte(ec.at("58")), byte(ec.at("5c")), byte(ec.at("59")), byte(ec.at("5d"))}});
    bus.seedSmb(1, deviceRails.c1v0);
    bus.seedSmb(2, deviceRails.pll);
    const auto tmc = uint(device.at("tmc_word"), 65535);
    bus.seedTmc(static_cast<std::uint8_t>(tmc >> 8), static_cast<std::uint8_t>(tmc));
    if (readback.has("enable_byte")) bus.enableReadback = byte(readback.at("enable_byte"));

    Edits edits;
    for (const auto &control : tr5FirstControls()) edits.emplace(control.control, "");
    bool checked = flag(in.at("checked"));
    const auto &saved = in.at("edits");
    check(saved.kind == Json::Object, "Expected original TR5 first Apply edits");
    for (const auto &entry : saved.members) {
        check(entry.second.kind == Json::String, "Expected QLineEdit text");
        setEdit(edits, entry.first, entry.second.text);
    }
    if (overrides) for (const auto &entry : *overrides) {
        if (entry.first == "checkBox") {
            check(entry.second == "0" || entry.second == "1", "Expected Enable index 0 or 1");
            checked = entry.second == "1";
        } else setEdit(edits, entry.first, entry.second);
    }

    out.fields.emplace_back("label_44", "CLK1 caption", "retranslateUi", "CLK1");
    out.fields.emplace_back("label_45", "CLK0 caption", "retranslateUi", "CLK0", d2);
    out.fields.emplace_back("label_48", "Core1 Offset value cell", "retranslateUi", "TMC");
    out.fields.emplace_back("translated_label_49", "Core1 Offset caption", "retranslateUi", "Core1 Offset");
    initial.clocksTo(out, d2, "opening_");
    publishRails(out, initial, route, initialRails, "opening_");
    publishEnable(out, "opening_", initialEnable);

    apply(out, bus, route, edits);
    out.tmcState = bus.tmcState();
    out.fields.emplace_back("tmc_stored_word", "TMC fixture word", std::to_string(out.tmcState.initialWord),
                            std::to_string(out.tmcState.storedWord));
    const auto begin = bus.transfers.size();
    applyTr5FirstEnable(bus, checked);
    transfers(out, bus, begin, begin + 4);
    out.fields.emplace_back("requested_checkBox", "Enable", "isChecked", checked ? "true" : "false");
    transfers(out, bus, begin + 4, bus.transfers.size());
    out.fields.emplace_back("pushButton", "Write", "Apply", "Applied!");
    sampled.clocksTo(out, d2, "");
    const auto after = bus.transfers.size();
    bus.write(0, 0x28, 0);
    const FixedRails refreshed{bus.readSmb(1), bus.readSmb(2)};
    transfers(out, bus, after, bus.transfers.size());
    publishRails(out, sampled, route, refreshed, "");
    Tr5FirstApplyResult enable;
    readTr5RefreshEnable(bus, enable);
    transfers(out, bus, bus.transfers.size() - 1, bus.transfers.size());
    publishEnable(out, "", enable.enableByte);
    out.firstEnableReadback = (enable.enableByte >> 3) & 1;
    for (const auto &control : tr5FirstControls()) {
        const auto caption = std::string(control.control) == "lineEdit_23"
            ? std::to_string(sampled.offset[2]) : std::string(control.label);
        out.panelTextEdits.emplace_back(control.control, caption, edits.at(control.control));
    }
    out.panelTextEdits.emplace_back("checkBox", "Enable", checked ? "1" : "0", 1, 0);
}
} }
