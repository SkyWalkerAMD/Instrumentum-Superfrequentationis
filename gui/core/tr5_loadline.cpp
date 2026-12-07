// SPDX-License-Identifier: GPL-2.0-only
#include "tr5_loadline.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <cerrno>
#include <cstring>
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

std::size_t skipQtSpace(const std::string &text, std::size_t pos) {
    // QString::toUInt uses the C locale, with QChar whitespace at the edges.
    // Match the UTF-8 bytes here so CLI and GUI imports have the same result.
    static const char *const multibyte[] = {
        "\xc2\x85", "\xc2\xa0", "\xe1\x9a\x80", "\xe2\x80\x80", "\xe2\x80\x81",
        "\xe2\x80\x82", "\xe2\x80\x83", "\xe2\x80\x84", "\xe2\x80\x85", "\xe2\x80\x86",
        "\xe2\x80\x87", "\xe2\x80\x88", "\xe2\x80\x89", "\xe2\x80\x8a", "\xe2\x80\xa8",
        "\xe2\x80\xa9", "\xe2\x80\xaf", "\xe2\x81\x9f", "\xe3\x80\x80"
    };
    while (pos < text.size()) {
        const auto ch = static_cast<unsigned char>(text[pos]);
        if (ch == ' ' || (ch >= '\t' && ch <= '\r')) { ++pos; continue; }
        if (ch < 0x80) break;
        const auto start = pos;
        for (const char *space : multibyte) {
            const auto length = std::strlen(space);
            if (text.compare(pos, length, space) == 0) { pos += length; break; }
        }
        if (pos == start) break;
    }
    return pos;
}

std::uint16_t requestedWord(const std::string &text) {
    // Only 2..8 reach the switch table. All other decoded uints, including the
    // zero returned by QString::toUInt on conversion failure, use the first word.
    std::size_t pos = skipQtSpace(text, 0);
    if (pos < text.size() && text[pos] == '+') ++pos;
    while (pos < text.size() && text[pos] == '0') ++pos;
    if (pos == text.size() || text[pos] < '2' || text[pos] > '8') return levelWords[0];
    const unsigned level = static_cast<unsigned>(text[pos++] - '0');
    return skipQtSpace(text, pos) == text.size() ? levelWords[level - 1] : levelWords[0];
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
                                     Tr5LoadlineResult &result) {
    auto &device = devices_[channel];
    const auto address = addresses_[channel];
    auto &log = result.transfers;
    log.push_back({Tr5LoadlineOp::StopEc, 4, 0, 0, true});
    log.push_back({Tr5LoadlineOp::SelectPage, address, 0, 0, true});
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

void Tr5LoadlineSimulation::readBoth(Tr5LoadlineResult &result) {
    for (std::size_t i = 0; i < devices_.size(); ++i) transfer(i, false, 0, result);
}

Tr5LoadlineResult Tr5LoadlineSimulation::refresh() {
    Tr5LoadlineResult result;
    result.supported = board_ != Tr5Board::Unsupported;
    if (result.supported) readBoth(result);
    return result;
}

Tr5LoadlineResult Tr5LoadlineSimulation::apply(const std::string &vcore0Text,
                                              const std::string &vcore1Text) {
    Tr5LoadlineResult result;
    if (board_ == Tr5Board::Unsupported) return result;
    result.supported = true;
    if (!vcore0Text.empty()) transfer(0, true, requestedWord(vcore0Text), result);
    if (!vcore1Text.empty()) transfer(1, true, requestedWord(vcore1Text), result);
    result.appliedNotice = true; // The original always shows Write / Applied! before refresh.
    readBoth(result);
    return result;
}

void decodeTr5LoadlineAction(const std::string &action, const capture_json::Json &inputs,
                             BoardPanelResult &result, const std::array<std::string, 2> *edits) {
    using namespace capture_json;
    if (action != "loadline-refresh" && action != "loadline-apply") {
        result.error = -ENOTSUP;
        result.detail = "Unknown TR5 board action";
        return;
    }
    const auto &devices = inputs.at("devices");
    check(devices.kind == Json::Array && devices.items.size() == 2, "Expected two load-line devices");
    const auto status = static_cast<std::uint8_t>(uint(inputs.at("probe_status"), 255));
    const auto board = matchTr5Board(result.pciVendor, result.dmiProduct);
    Tr5LoadlineSimulation simulation(board, status, {{captureDevice(devices.items[0]),
                                                       captureDevice(devices.items[1])}});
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
    const auto run = (edits || action == "loadline-apply") ?
        simulation.apply(result.vcore0Input, result.vcore1Input) : simulation.refresh();
    if (!run.supported) {
        result.error = -ENODEV;
        result.detail = "Load-line controls require the matching TR5 board";
        return;
    }
    result.panel = "tr5_mb2";
    for (const auto &op : run.transfers) {
        if (op.kind != Tr5LoadlineOp::WriteWord) continue;
        const bool first = op.address == run.readings[0].address;
        result.fields.emplace_back(first ? "lineEdit_8" : "lineEdit_13",
            first ? "VCore0 LL write" : "VCore1 LL write", registerValue(op.address, op.value, true),
            op.completed ? "Accepted by simulation" : "Rejected by simulation");
    }
    if (run.appliedNotice) result.fields.emplace_back("pushButton_2", "Write", "", "Applied!");
    for (std::size_t i = 0; i < run.readings.size(); ++i) {
        const auto &reading = run.readings[i];
        result.fields.emplace_back(i == 0 ? "label_20" : "label_27", i == 0 ? "VCore0 LL" : "VCore1 LL",
            registerValue(reading.address, reading.rawWord, reading.available),
            reading.available ? std::to_string(reading.level) : "Unavailable in simulation");
    }
}
} }
