// SPDX-License-Identifier: GPL-2.0-only
#include "tr5_full_refresh.h"
#include "board_clock_generator.h"
#include "board_panel.h"
#include "bounded_json.h"
#include "tr5_first_apply.h"
#include "tr5_loadline.h"
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
std::string hexByte(unsigned value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0x" << std::hex << std::setw(2) << std::setfill('0') << value;
    return out.str();
}

struct FullWait {
    int clock = -1, reg = -1, loadlineAddress = -1;
};

FullWait configureFullRefresh(const capture_json::Json &full, Tr5FirstApplyBus &bus,
                              const Tr5LoadlineSimulation &loadlines) {
    using namespace capture_json;
    for (std::uint8_t index = 0; index <= 4; ++index)
        check(bus.hasSelector(index), "Full TR5 refresh needs all five EC selectors");
    check(bus.hasSmb(1) && bus.hasSmb(2), "Full TR5 refresh needs both SMB commands on 0x22");
    FullWait pending;
    if (!full.has("wait")) return pending;
    const auto &wait = full.at("wait");
    check(wait.kind == Json::Object && wait.members.size() == 2, "Expected one pending source and register");
    const auto reg = static_cast<std::uint8_t>(uint(wait.at("reg"), 255));
    if (wait.has("selector")) {
        const auto selector = static_cast<std::uint8_t>(uint(wait.at("selector"), 4));
        check(reg == 7 || reg == 8 || reg == 5 || (selector < 4 && (reg == 9 || reg == 10)),
              "The selected TR5 rail has no refresh read at that register");
        bus.waitOnRefreshRail(selector, reg);
    } else if (wait.has("clock")) {
        const auto &clock = wait.at("clock");
        check(equals(clock, Json::String, "fd1") || equals(clock, Json::String, "fd0"), "Unknown TR5 clock");
        pending.clock = clock.text == "fd1" ? 1 : 0;
        check((reg >= 0xe4 && reg <= 0xe7) || reg == (pending.clock == 1 ? 0xf0 : 0xe0),
              "The selected TR5 clock has no refresh read at that register");
    } else {
        const auto address = uint(wait.at("address"), 255);
        if (address == 0x22) {
            check(reg == 1 || reg == 2, "Unknown TR5 voltage SMB command");
            bus.waitOnRefreshSmb(reg);
        } else {
            check(loadlines.hasAddress(address) && reg == 0x28, "Unknown TR5 load-line SMB target");
            pending.loadlineAddress = static_cast<int>(address);
        }
    }
    pending.reg = reg;
    return pending;
}

void checkPriorDisplay(const capture_json::Json &full) {
    using namespace capture_json;
    if (!full.has("prior_display")) return;
    const auto &prior = full.at("prior_display");
    check(prior.kind == Json::Object, "Expected prior TR5 display texts by control name");
    for (const auto &item : prior.members) {
        const auto &name = item.first;
        bool known = name == "d1_5" || name == "d1_6" || name == "label_20" ||
                     name == "label_27" || name == "checkBox";
        for (const auto &control : tr5FirstControls())
            if (name == control.readbackControl) known = true;
        check(known && item.second.kind == Json::String, "Invalid prior TR5 display control or text");
        if (name == "checkBox")
            check(item.second.text == "true" || item.second.text == "false", "Invalid prior checkbox text");
    }
}

void appendRetainedFields(const capture_json::Json &full, unsigned clocksDone, bool labelsDone,
                          bool fd0Visible, BoardPanelResult &result) {
    if (!full.has("prior_display")) return;
    const auto &prior = full.at("prior_display");
    const auto retain = [&](const char *control, const char *label, bool visible) {
        if (prior.has(control))
            result.fields.emplace_back(control, label, "Previous display", prior.at(control).text, visible);
    };
    if (clocksDone == 0) retain("d1_5", "CLK1", true);
    if (clocksDone < 2) retain("d1_6", "CLK0", fd0Visible);
    if (!labelsDone) {
        for (const auto &control : tr5FirstControls()) retain(control.readbackControl, control.label, true);
        retain("label_20", "VCore0 LL", true);
        retain("label_27", "VCore1 LL", true);
    }
    if (prior.has("checkBox")) {
        // A first-Apply click uses the operator's current check state. Until
        // the last read returns, the original slot has not called setChecked.
        auto previous = prior.at("checkBox").text;
        if (result.firstEdits.checked >= 0) previous = result.firstEdits.checked ? "true" : "false";
        result.fields.emplace_back("checkBox", "Enable", "Previous display", previous);
    }
}
}

void appendTr5BeforeRefreshDisplay(const capture_json::Json &inputs, BoardPanelResult &result) {
    using namespace capture_json;
    if (inputs.has("full_refresh")) {
        const auto &full = inputs.at("full_refresh");
        check(full.kind == Json::Object, "Expected TR5 full_refresh inputs");
        checkPriorDisplay(full);
        if (full.has("prior_display")) {
            const bool hasClock0 = full.at("prior_display").has("d1_6");
            bool visible = true;
            if (hasClock0 || full.has("responds_at_d2")) {
                const auto &probe = full.at("responds_at_d2");
                check(probe.kind == Json::Boolean, "Expected the D2 probe response");
                visible = probe.text == "true";
            }
            appendRetainedFields(full, 0, false, visible, result);
        }
    }
}

void appendTr5FullRefresh(const capture_json::Json &inputs, Tr5FirstApplyBus &bus,
                          Tr5LoadlineSimulation &loadlines, BoardPanelResult &result) {
    using namespace capture_json;
    const auto &full = inputs.at("full_refresh");
    check(full.kind == Json::Object, "Expected TR5 full_refresh inputs");
    checkPriorDisplay(full);
    const auto &clockProbe = full.at("responds_at_d2");
    check(clockProbe.kind == Json::Boolean, "Expected the D2 probe response");
    const bool fd0Visible = clockProbe.text == "true";
    const auto clocks = parseClockGeneratorFixture(full);
    const auto wait = configureFullRefresh(full, bus, loadlines);
    result.panel = "tr5_mb2";
    result.firstEnableReadback = -1;

    // The original updates the two QLineEdits immediately. The twelve rail
    // labels and both load-line labels wait for all intervening data reads.
    const auto pendingSmb = [&](unsigned clocksDone, unsigned address, unsigned reg) {
        result.detail = "Waiting for SMB data during TR5 refresh";
        appendRetainedFields(full, clocksDone, false, fd0Visible, result);
        result.fields.emplace_back("tr5_mb2", "Pending SMB read",
            "SMB[" + hexByte(address) + " cmd=" + hexByte(reg) + "]", "Waiting for data");
    };
    for (int fd = 1; fd >= 0; --fd) {
        if (!appendBoardClockChannel(clocks, fd == 1, fd == 1 || fd0Visible, wait.clock == fd ? wait.reg : -1, result)) {
            pendingSmb(static_cast<unsigned>(1 - fd), 0xd2, static_cast<unsigned>(wait.reg));
            return;
        }
    }
    Tr5FirstApplyResult sampled;
    try {
        readTr5RefreshRails(bus, sampled);
    } catch (const Tr5RefreshRailPending &pending) {
        result.detail = "Waiting for rail data after both clock fields were updated";
        appendRetainedFields(full, 2, false, fd0Visible, result);
        const auto raw = "EC[bank=0x04 selector=" + std::to_string(pending.selector) +
            " reg=" + hexByte(pending.reg) + "]";
        result.fields.emplace_back("tr5_mb2", "Pending EC read", raw, "Waiting for data");
        return;
    } catch (const Tr5RefreshSmbPending &pending) {
        pendingSmb(2, 0x22, pending.command);
        return;
    }

    const auto vrm = loadlines.refresh(wait.loadlineAddress);
    for (const auto &op : vrm.transfers) {
        if (op.kind == Tr5LoadlineOp::ReadWord)
            check(op.completed, "Full TR5 refresh needs a returned word from each completed load-line read");
    }
    if (vrm.pendingAddress >= 0) {
        pendingSmb(2, static_cast<unsigned>(vrm.pendingAddress), 0x28);
        return;
    }
    for (const auto &control : tr5FirstControls())
        result.fields.push_back(tr5RefreshControlField(control, sampled));
    for (std::size_t i = 0; i < vrm.readings.size(); ++i)
        result.fields.push_back(tr5LoadlineField(vrm.readings[i], i == 0));

    // The final checkbox read is later than every label update in this slot.
    readTr5RefreshEnable(bus, sampled);
    if (!sampled.gotEnable) {
        result.detail = "Waiting for Enable readback after the clock and rail fields were updated";
        appendRetainedFields(full, 2, true, fd0Visible, result);
        result.fields.emplace_back("checkBox", "Pending EC read", "EC[bank=0x02 reg=0x5d]", "Waiting for data");
        return;
    }
    result.firstEnableReadback = (sampled.enableByte & 8) ? 1 : 0;
    result.fields.emplace_back("checkBox", "Enable", "EC[bank=0x02 reg=0x5d]=" + hexByte(sampled.enableByte),
                               result.firstEnableReadback ? "true" : "false");
}

void appendTr5FullRefresh(const capture_json::Json &inputs, Tr5FirstApplyBus &bus,
                          BoardPanelResult &result) {
    const auto board = matchTr5Board(result.pciVendor, result.dmiProduct);
    capture_json::check(board != Tr5Board::Unsupported, "Full refresh requires a matching TR5 board");
    auto loadlines = parseTr5LoadlineSimulation(board, inputs.at("full_refresh"));
    appendTr5FullRefresh(inputs, bus, loadlines, result);
}

void decodeTr5FullRefresh(const capture_json::Json &inputs, BoardPanelResult &result) {
    auto bus = makeTr5RefreshBus(inputs);
    result.tmcState = bus.tmcState();
    appendTr5FullRefresh(inputs, bus, result);
}
} }
