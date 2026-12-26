// SPDX-License-Identifier: GPL-2.0-only
#include "r4_wrx90_b.h"
#include "board_panel.h"
#include "bounded_json.h"
#include "r4_trx50_a.h"
#include <array>
#include <memory>

namespace octool { namespace core {
namespace {
std::string hexByte(unsigned value) {
    const char digits[] = "0123456789abcdef";
    return std::string("0x") + digits[value >> 4] + digits[value & 15];
}

enum class Presence { Pending, Absent, Present };

Presence appendProbe(unsigned address, int status, BoardPanelResult &result) {
    const std::string label = "Probe " + hexByte(address);
    // is_device_ecsmb (ELF VA 0x3a3cb0): four EC writes in bank zero,
    // followed by a single status read. None of the writes has a readback.
    const unsigned writes[][2] = {{0x28, 0}, {2, address}, {3, 0}, {0, 7}};
    for (const auto &write : writes) {
        result.fields.emplace_back("is_device_ecsmb", label,
            "EC[bank=0x00 reg=" + hexByte(write[0]) + "]=" + hexByte(write[1]), "Write requested");
    }
    const std::string reg = "EC[bank=0x00 reg=0x01]";
    if (status < 0) {
        result.fields.emplace_back("is_device_ecsmb", label, reg, "No returned byte");
        result.detail = label + " has no captured EC status byte";
        return Presence::Pending;
    }
    // legacy_quirk: TEST AL,0x1f followed by SETE AL at 0x3a3d25 accepts 0x00 as
    // present. It never polls or tests the completion bit (0x80).
    const bool present = (status & 0x1f) == 0;
    result.fields.emplace_back("is_device_ecsmb", label,
        reg + "=" + hexByte(static_cast<unsigned>(status)), present ? "Present" : "Absent");
    return present ? Presence::Present : Presence::Absent;
}
}

void decodeTr5ConstructorProbes(const capture_json::Json &inputs, BoardPanelResult &result) {
    using namespace capture_json;
    const bool readClocks = result.action == "clocks-init-refresh";
    check(readClocks || result.action == "constructor-probes", "Unknown TR5 constructor action");
    const auto &captured = inputs.at("probe_statuses");
    check(captured.kind == Json::Array && captured.items.size() <= 2,
          "Expected at most two EC probe status bytes in D2, 6c order");
    std::array<int, 2> statuses{{-1, -1}};
    for (std::size_t i = 0; i < captured.items.size(); ++i)
        statuses[i] = static_cast<int>(uint(captured.items[i], 255));

    const auto prior = inputs.has("clock_generator")
        ? parseTr5ClockPriorDisplay(inputs.at("clock_generator")) : std::map<std::string, std::string>();
    const auto clockText = [&](const char *name) -> std::string {
        const auto item = prior.find(name);
        return item == prior.end() ? std::string() : item->second;
    };
    const auto retainBeforeRefresh = [&](bool clk0Visible) {
        if (prior.empty()) return;
        result.fields.emplace_back("d1_5", "CLK1", "Initial text", clockText("d1_5"));
        // On the absent-D2 branch the hide event already carries CLK0's text.
        if (clk0Visible) result.fields.emplace_back("d1_6", "CLK0", "Initial text", clockText("d1_6"));
    };
    result.panel = "tr5_mb2";
    const auto d2 = appendProbe(0xd2, statuses[0], result);
    if (d2 == Presence::Pending) {
        retainBeforeRefresh(true);
        return;
    }
    const bool d2Present = d2 == Presence::Present;
    std::unique_ptr<Tr5ClockSimulation> clock;
    if (d2Present || (readClocks && statuses[1] >= 0))
        clock.reset(new Tr5ClockSimulation(inputs.at("clock_generator")));
    if (d2Present) {
        if (!clock->appendFd1Stepsize(result)) return;
    } else {
        // 0x9ce367 sets the missing-D2 flag before the two setHidden calls.
        result.fields.emplace_back("label_45", "CLK0 caption", "this+0xe9=1, setHidden(true)", "CLK0", false);
        result.fields.emplace_back("d1_6", "CLK0", "setHidden(true)", clockText("d1_6"), false);
    }

    const auto sixC = appendProbe(0x6c, statuses[1], result);
    if (sixC == Presence::Pending) {
        retainBeforeRefresh(d2Present);
        return;
    }
    const bool alternate = sixC == Presence::Present;
    result.fields.emplace_back("tr5_mb2", "Load-line device addresses",
        alternate ? "this+0x30=1" : "this+0x30=0 (initial)",
        alternate ? "0xac, 0xb0" : "0x88, 0xa0");
    result.fields.emplace_back("tr5_mb2", "Refresh", "call tr5_mb2::refresh", "Entered");
    if (!readClocks) retainBeforeRefresh(d2Present);
    else if (clock->appendReadback(d2Present, result))
        result.detail = "Clock refresh completed through CLK0";
}
} }
