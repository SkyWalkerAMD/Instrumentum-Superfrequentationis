// SPDX-License-Identifier: GPL-2.0-only
#include "tr5_loadline.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"
#include "r4_trx50_b.h"
#include <cerrno>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
constexpr std::uint16_t levelWords[] = {
    0xc8e1, 0xc8c3, 0xc8a7, 0xc88c, 0xc870, 0xc835, 0xc81c, 0xc801
};

unsigned readLevel(std::uint16_t raw) {
    // rd_ll_tr5 uses these inclusive lower bounds. Level 8 includes zero.
    for (unsigned i = 0; i < 7; ++i) {
        if (raw >= levelWords[i]) return i + 1;
    }
    return 8;
}

std::uint16_t requestedWord(const std::string &text) {
    return levelWords[boardQtLoadlineLevel(text) - 1];
}

Tr5LoadlineDevice captureDevice(const capture_json::Json &item) {
    using namespace capture_json;
    const auto option = [&](const char *name) {
        if (!item.has(name)) return true;
        const auto &v = item.at(name);
        check(v.kind == Json::Boolean, "Expected Boolean load-line device option");
        return v.text == "true";
    };
    return Tr5LoadlineDevice(static_cast<std::uint16_t>(uint(item.at("raw"), 65535)),
                             option("readable"), option("accepts_write"));
}

std::string registerValue(std::uint8_t address, std::uint16_t word, bool hasValue) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0x" << std::hex << std::setfill('0') << std::setw(2) << unsigned(address) << "[0x28]";
    if (hasValue) out << "=0x" << std::setw(4) << word;
    return out.str();
}
}

Tr5LoadlineSimulation::Tr5LoadlineSimulation(Tr5Board board, std::uint8_t probe6cStatus,
                                             const std::array<Tr5LoadlineDevice, 2> &devices)
    : board_(board), addresses_{{0x88, 0xa0}}, devices_(devices) {
    if ((probe6cStatus & 0x1f) == 0) addresses_ = {{0xac, 0xb0}};
}

void Tr5LoadlineSimulation::transfer(std::size_t channel, bool write, std::uint16_t value,
                                     Tr5LoadlineResult &result, int pendingAddress) {
    auto &device = devices_[channel];
    const auto address = addresses_[channel];
    auto &log = result.transfers;
    log.push_back({Tr5LoadlineOp::StopEc, 4, 0, 0, true});
    log.push_back({Tr5LoadlineOp::SelectPage, address, 0, 0, true});
    if (!write && address == pendingAddress) {
        result.pendingAddress = address;
        return;
    }
    if (write) {
        log.push_back({Tr5LoadlineOp::WriteWord, address, 0x28, value, device.acceptsWordWrite});
        if (device.acceptsWordWrite) device.rawWord = value;
    } else {
        auto &reading = result.readings[channel];
        reading.address = address;
        reading.available = device.readable;
        if (device.readable) {
            reading.rawWord = device.rawWord;
            reading.level = readLevel(device.rawWord);
        }
        log.push_back({Tr5LoadlineOp::ReadWord, address, 0x28, reading.rawWord, device.readable});
    }
    log.push_back({Tr5LoadlineOp::StartEc, 4, 0, 2, true});
}

void Tr5LoadlineSimulation::readBoth(Tr5LoadlineResult &result, int pendingAddress) {
    for (std::size_t i = 0; i < devices_.size(); ++i) {
        transfer(i, false, 0, result, pendingAddress);
        if (result.pendingAddress >= 0) break;
    }
}

Tr5LoadlineResult Tr5LoadlineSimulation::refresh(int pendingAddress) {
    Tr5LoadlineResult result;
    result.supported = board_ != Tr5Board::Unsupported;
    if (result.supported) readBoth(result, pendingAddress);
    return result;
}

Tr5LoadlineResult Tr5LoadlineSimulation::writeEdits(const std::string &vcore0Text,
                                                    const std::string &vcore1Text) {
    Tr5LoadlineResult result;
    if (board_ == Tr5Board::Unsupported) return result;
    result.supported = true;
    if (!vcore0Text.empty()) transfer(0, true, requestedWord(vcore0Text), result);
    if (!vcore1Text.empty()) transfer(1, true, requestedWord(vcore1Text), result);
    // legacy_quirk: tr5_second_apply_unconditional_notice. Empty or rejected writes still show Applied!.
    result.appliedNotice = true;
    return result;
}

Tr5LoadlineResult Tr5LoadlineSimulation::apply(const std::string &vcore0Text,
                                              const std::string &vcore1Text) {
    auto result = writeEdits(vcore0Text, vcore1Text);
    if (result.supported) readBoth(result);
    return result;
}

Tr5LoadlineSimulation parseTr5LoadlineSimulation(Tr5Board board, const capture_json::Json &inputs) {
    using namespace capture_json;
    const auto &devices = inputs.at("devices");
    check(devices.kind == Json::Array && devices.items.size() == 2, "Expected two load-line devices");
    const auto status = static_cast<std::uint8_t>(uint(inputs.at("probe_status"), 255));
    return Tr5LoadlineSimulation(board, status, {{captureDevice(devices.items[0]), captureDevice(devices.items[1])}});
}

BoardPanelField tr5LoadlineField(const Tr5LoadlineReading &reading, bool first) {
    return {first ? "label_20" : "label_27", first ? "VCore0 LL" : "VCore1 LL",
            registerValue(reading.address, reading.rawWord, reading.available),
            reading.available ? std::to_string(reading.level) : "Unavailable in simulation"};
}

void decodeTr5LoadlineAction(const std::string &action, const capture_json::Json &inputs,
                             BoardPanelResult &result, const std::array<std::string, 2> *edits) {
    using namespace capture_json;
    if (action != "loadline-refresh" && action != "loadline-apply") {
        result.error = -ENOTSUP;
        result.detail = "Unknown TR5 board action";
        return;
    }
    const auto board = matchTr5Board(result.pciVendor, result.dmiProduct);
    auto simulation = parseTr5LoadlineSimulation(board, inputs);
    if (action == "loadline-apply") {
        const auto &first = inputs.at("vcore0"), &second = inputs.at("vcore1");
        check(first.kind == Json::String && second.kind == Json::String, "Expected both load-line edit texts");
        result.vcore0Input = first.text;
        result.vcore1Input = second.text;
    }
    if (edits) {
        result.vcore0Input = (*edits)[0];
        result.vcore1Input = (*edits)[1];
        result.action = "loadline-apply";
    }
    if (board == Tr5Board::Unsupported) {
        result.error = -ENODEV;
        result.detail = "Load-line controls require the matching TR5 board";
        return;
    }
    result.panel = "tr5_mb2";
    Tr5LoadlineResult run;
    if (edits || action == "loadline-apply")
        run = simulation.writeEdits(result.vcore0Input, result.vcore1Input);
    for (const auto &op : run.transfers) {
        if (op.kind != Tr5LoadlineOp::WriteWord) continue;
        const bool first = op.address == simulation.address(0);
        result.fields.emplace_back(first ? "lineEdit_8" : "lineEdit_13",
            first ? "VCore0 LL write" : "VCore1 LL write", registerValue(op.address, op.value, true),
            op.completed ? "Accepted by simulation" : "Rejected by simulation");
    }
    if (run.appliedNotice) result.fields.emplace_back("pushButton_2", "Write", "", "Applied!");
    if (inputs.has("full_refresh")) {
        appendTr5LoadlinePanelRefresh(inputs, simulation, result);
        return;
    }
    const auto readback = simulation.refresh();
    for (std::size_t i = 0; i < readback.readings.size(); ++i)
        result.fields.push_back(tr5LoadlineField(readback.readings[i], i == 0));
}
} }
