// SPDX-License-Identifier: GPL-2.0-only
#include "r4_trx50_a.h"
#include "r4_wrx90_b.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <algorithm>
#include <array>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::check;
using capture_json::Json;

std::string hexValue(unsigned value, int digits) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0x" << std::hex << std::setw(digits) << std::setfill('0') << value;
    return out.str();
}

std::vector<std::uint8_t> clockBytes(const Json &source) {
    check(source.kind == Json::Array && source.items.size() <= 5,
          "Expected up to five returned clock register bytes in read order");
    std::vector<std::uint8_t> bytes;
    for (const auto &item : source.items)
        bytes.push_back(static_cast<std::uint8_t>(capture_json::uint(item, 255)));
    return bytes;
}

std::array<unsigned, 5> clockRegisters(bool fd1) {
    return {{0xe7, 0xe6, 0xe5, 0xe4, fd1 ? 0xf0u : 0xe0u}};
}

std::string regName(unsigned page, unsigned reg) {
    return "D2 page=" + hexValue(page, 2) + " reg=" + hexValue(reg, 2);
}
}

Tr5ClockSimulation::Tr5ClockSimulation(const Json &config)
    : page_(capture_json::uint(config.at("initial_page"), 255)) {
    const auto &pages = config.at("pages");
    check(pages.kind == Json::Array && !pages.items.empty(), "Expected simulated clock generator pages");
    for (const auto &item : pages.items) {
        const unsigned page = capture_json::uint(item.at("page"), 255);
        Page state{0, 2, capture_json::uint(item.at("c2"), 65535),
                   {clockBytes(item.at("fd1")), clockBytes(item.at("fd0"))}};
        const auto &word = item.at("c0");
        if (word.kind == Json::Array) {
            // Rd_ECSMB_Word reads the low and then the high EC data byte.
            check(word.items.size() <= 2, "Expected up to two C0 word reply bytes");
            state.c0Bytes = static_cast<unsigned>(word.items.size());
            for (unsigned i = 0; i < state.c0Bytes; ++i)
                state.c0 |= capture_json::uint(word.items[i], 255) << (8 * i);
        } else {
            state.c0 = capture_json::uint(word, 65535);
        }
        check(pages_.emplace(page, std::move(state)).second, "Duplicate clock generator page");
    }
    if (config.has("reject_writes")) {
        const auto &reject = config.at("reject_writes");
        check(reject.kind == Json::Array, "Expected clock write rejection list");
        for (const auto &op : reject.items) {
            check(op.kind == Json::String && (op.text == "step-page" || op.text == "step-c0" ||
                  op.text == "step-c2" || op.text == "fd1-page" || op.text == "fd0-page"),
                  "Unknown clock write rejection");
            check(rejected_.insert(op.text).second, "Duplicate clock write rejection");
        }
    }
    priorDisplay_ = parseTr5ClockPriorDisplay(config);
    if (config.has("c0_statuses")) {
        const auto &statuses = config.at("c0_statuses");
        check(statuses.kind == Json::Array, "Expected captured C0 word-read completion status bytes");
        capturedC0Statuses_ = true;
        for (const auto &status : statuses.items) c0Statuses_.push_back(capture_json::uint(status, 255));
    }
    if (config.has("wait")) {
        const auto &wait = config.at("wait");
        const auto &phase = wait.at("phase");
        check(phase.kind == Json::String, "Expected clock wait phase");
        waitPhase_ = phase.text;
        waitReg_ = static_cast<int>(capture_json::uint(wait.at("reg"), 255));
        if (waitPhase_ == "step") {
            check(waitReg_ == 0xc0, "Step-size initialization only reads C0");
        } else {
            check(waitPhase_ == "fd1" || waitPhase_ == "fd0", "Unknown clock read phase");
            const auto regs = clockRegisters(waitPhase_ == "fd1");
            check(std::find(regs.begin(), regs.end(), static_cast<unsigned>(waitReg_)) != regs.end(),
                  "The selected clock channel does not read this register");
        }
    }
}

Tr5ClockSimulation::Page &Tr5ClockSimulation::currentPage() {
    const auto it = pages_.find(page_);
    check(it != pages_.end(), "Missing captured registers for the selected clock generator page");
    return it->second;
}

void Tr5ClockSimulation::selectPage(unsigned target, const char *operation, BoardPanelResult &result) {
    const bool accepted = rejected_.count(operation) == 0;
    const auto raw = regName(page_, 0xfd) + " request=" + hexValue(target, 2);
    if (accepted) page_ = target;
    result.fields.emplace_back("D2", operation, raw, std::string(accepted ? "Accepted" : "Rejected") +
                               " by simulation, selected page " + hexValue(page_, 2));
}

void Tr5ClockSimulation::writeWord(unsigned reg, unsigned value, unsigned &stored, const char *operation,
                                   BoardPanelResult &result) {
    const bool accepted = rejected_.count(operation) == 0;
    const auto raw = regName(page_, reg) + " request=" + hexValue(value, 4);
    if (accepted) stored = value;
    // This is the fixture state, not an extra bus read. The native helper
    // never reads C0/C2 back to acknowledge either write.
    result.fields.emplace_back("D2", operation, raw, std::string(accepted ? "Accepted" : "Rejected") +
                               " by simulation, stored " + hexValue(stored, 4));
}

bool Tr5ClockSimulation::pollC0(BoardPanelResult &result) const {
    if (!capturedC0Statuses_) return true;
    unsigned attemptDelays = 0, delays = 0, attempts = 1;
    for (const unsigned status : c0Statuses_) {
        // Rd_ECSMB_Word 0x3a42c0..0x3a42f0. legacy_quirk: completion after
        // delay 50 restarts the command. Another busy status after delay 51
        // falls through to the EC data window as if completion had arrived.
        const bool ready = (status & 0x80) != 0;
        if (ready && attemptDelays == 50) {
            ++attempts;
            attemptDelays = 0;
        } else if (ready || attemptDelays == 51) {
            result.fields.emplace_back("D2", "step-c0-completion",
                "commands=" + std::to_string(attempts) + " delays_100us=" + std::to_string(delays),
                ready ? "Completion bit set" : "Reading data with completion bit clear");
            return true;
        } else {
            ++attemptDelays;
            ++delays;
        }
    }
    result.detail = "Waiting for the next captured C0 completion status";
    if (!priorDisplay_.empty()) retainClocks(true, true, result);
    result.fields.emplace_back("D2", "step-c0-completion",
        "commands=" + std::to_string(attempts) + " delays_100us=" + std::to_string(delays), "Waiting for data");
    return false;
}

void Tr5ClockSimulation::retainClocks(bool fd1Pending, bool d2Present, BoardPanelResult &result) const {
    const auto retain = [&](const char *name, const char *label, bool visible) {
        const auto it = priorDisplay_.find(name);
        result.fields.emplace_back(name, label, "Initial text",
                                   it == priorDisplay_.end() ? std::string() : it->second, visible);
    };
    if (fd1Pending) retain("d1_5", "CLK1", true);
    retain("d1_6", "CLK0", d2Present);
}

bool Tr5ClockSimulation::appendFd1Stepsize(BoardPanelResult &result) {
    // set_cg_fd1_stepsize, 0x3a50a0. legacy_quirk: a rejected FD write
    // leaves subsequent commands on the previous page. Neither word write
    // is checked. Failure of the first one does not suppress the second.
    selectPage(2, "step-page", result);
    if (!pollC0(result)) return false;
    auto &state = currentPage();
    if (waitPhase_ == "step" || state.c0Bytes != 2) {
        result.detail = "Waiting for the C0 step-size word before the 6C probe";
        const auto partial = state.c0Bytes == 1 && waitPhase_ != "step"
            ? " low=" + hexValue(state.c0, 2) + " (high byte pending)" : std::string();
        if (!priorDisplay_.empty()) retainClocks(true, true, result);
        result.fields.emplace_back("D2", "step-read-c0", regName(page_, 0xc0) + partial, "Waiting for data");
        return false;
    }
    result.fields.emplace_back("D2", "step-read-c0", regName(page_, 0xc0), hexValue(state.c0, 4));
    writeWord(0xc0, state.c0 | 0x0280, state.c0, "step-c0", result);
    writeWord(0xc2, 0x0060, state.c2, "step-c2", result);
    return true;
}

bool Tr5ClockSimulation::appendReadback(bool d2Present, BoardPanelResult &result) {
    // tr5_mb2::refresh, 0x9cd670. Both selectors request page 1. The
    // constructor hides d1_6 on a failed D2 probe but this slot still reads
    // the channel and updates the hidden edit (legacy_quirk).
    // Both tr5_mb2 Apply slots also enter this read sequence after Applied!.
    // They do not consume typed clock text or call a frequency setter
    // (legacy_quirk). on_pushButton_7_clicked belongs to another panel.
    for (int channel = 1; channel >= 0; --channel) {
        const bool fd1 = channel == 1;
        selectPage(1, fd1 ? "fd1-page" : "fd0-page", result);
        const auto &readings = currentPage().readings;
        const auto &bytes = fd1 ? readings.fd1 : readings.fd0;
        const auto regs = clockRegisters(fd1);
        for (std::size_t i = 0; i < regs.size(); ++i) {
            if (i < bytes.size() && !(waitPhase_ == (fd1 ? "fd1" : "fd0") &&
                                      waitReg_ == static_cast<int>(regs[i]))) continue;
            result.detail = fd1 ? "Waiting for CLK1 readback" : "Waiting for CLK0 readback";
            retainClocks(fd1, d2Present, result);
            result.fields.emplace_back("D2", "Pending clock read", regName(page_, regs[i]), "Waiting for data");
            return false;
        }
        appendBoardClockChannel(readings, fd1, fd1 || d2Present, -1, result);
    }
    return true;
}
} }
