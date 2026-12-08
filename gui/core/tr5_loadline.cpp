// SPDX-License-Identifier: GPL-2.0-only
#include "tr5_loadline.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"
#include "r4_trx50_b.h"
#include "tr5_first_apply.h"
#include "tr5_full_refresh.h"
#include <cerrno>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
constexpr std::uint16_t levelWords[] = {
    0xc8e1, 0xc8c3, 0xc8a7, 0xc88c, 0xc870, 0xc835, 0xc81c, 0xc801
};
}

unsigned tr5LoadlineLevel(std::uint16_t raw) {
    // rd_ll_tr5 uses these inclusive lower bounds. Level 8 includes zero.
    for (unsigned i = 0; i < 7; ++i) {
        if (raw >= levelWords[i]) return i + 1;
    }
    return 8;
}

std::uint16_t tr5LoadlineWord(const std::string &text) {
    return levelWords[boardQtLoadlineLevel(text) - 1];
}

namespace {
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

using Phase = Tr5LoadlineWritePhase;
constexpr struct { const char *name; Phase phase; } phases[] = {
    {"stop", Phase::Stop}, {"page", Phase::Page}, {"page-status", Phase::PageStatus},
    {"word", Phase::Word}, {"word-status", Phase::WordStatus}, {"restore", Phase::Restore}
};

Tr5LoadlineWriteWait parseWriteWait(const capture_json::Json &value) {
    using namespace capture_json;
    check(value.kind == Json::Object && value.members.size() == 2, "Expected load-line write_wait channel and phase");
    Tr5LoadlineWriteWait wait;
    wait.channel = uint(value.at("channel"), 1);
    const auto &phase = value.at("phase");
    for (const auto &entry : phases) {
        if (equals(phase, Json::String, entry.name)) {
            wait.phase = entry.phase;
            return wait;
        }
    }
    throw std::invalid_argument("Unknown load-line write wait phase");
}

Tr5LoadlineWritePoll decodeWritePoll(const capture_json::Json &statuses) {
    using namespace capture_json;
    check(statuses.kind == Json::Array, "Expected load-line command completion status bytes");
    Tr5LoadlineWritePoll poll;
    poll.returned = false;
    unsigned counter = 0;
    for (const auto &status : statuses.items) {
        check(!poll.returned, "Extra status byte after a load-line command returned");
        const bool ready = (uint(status, 255) & 0x80u) != 0;
        // legacy_quirk: word_ready_on_poll_51_reissues and w790_rail_ec_byte_timeout.
        // Both helpers resend on reply 51 and fall through after reply 52 even when busy.
        if (ready && counter == 50) {
            ++poll.submissions;
            counter = 0;
        } else if (ready || counter == 51) {
            poll.returned = true;
        } else {
            ++counter;
        }
    }
    return poll;
}

int ecModeAfter(const Tr5LoadlineResult &run, int initial) {
    // legacy_quirk: tr5_loadline_restore_forces_ec_mode_two. stopec/startec
    // request literal 0/2 (ELF 0x3acd20/0x3acd70), irrespective of the incoming byte.
    for (const auto &op : run.transfers) {
        if (op.kind == Tr5LoadlineOp::StopEc || op.kind == Tr5LoadlineOp::StartEc) initial = op.value;
    }
    return initial;
}

void appendFrames(const Tr5LoadlineResult &run, BoardPanelResult &result) {
    std::string frames;
    for (const auto &op : run.transfers) {
        if (!frames.empty()) frames += ' ';
        switch (op.kind) {
        case Tr5LoadlineOp::StopEc: frames += "stop"; break;
        case Tr5LoadlineOp::SelectPage: frames += "page"; break;
        case Tr5LoadlineOp::WriteWord: frames += "word"; break;
        case Tr5LoadlineOp::StartEc: frames += "restore"; break;
        case Tr5LoadlineOp::ReadWord: break;
        }
    }
    result.fields.emplace_back("tr5_mb2", "Submitted write frames", "EC/SMBus", frames);
}

void appendEditTexts(const capture_json::Json &inputs, BoardPanelResult &result) {
    using namespace capture_json;
    if (inputs.has("prior_edits")) {
        const auto &prior = inputs.at("prior_edits");
        check(prior.kind == Json::Object, "Expected previous TR5 edit texts");
        std::size_t matched = 0;
        for (const auto &control : tr5FirstControls()) {
            if (!prior.has(control.control)) continue;
            const auto &text = prior.at(control.control);
            check(text.kind == Json::String, "Expected prior TR5 edit text");
            result.fields.emplace_back(control.control, control.label, "Previous edit", text.text);
            ++matched;
        }
        check(matched == prior.members.size(), "Unknown prior TR5 edit");
    }
    result.fields.emplace_back("lineEdit_8", "VCore0 edit", "Edit text", result.vcore0Input);
    result.fields.emplace_back("lineEdit_13", "VCore1 edit", "Edit text", result.vcore1Input);
}

void appendWriteWait(const capture_json::Json &inputs, const Tr5LoadlineSimulation &simulation,
                     const Tr5LoadlineResult &run, int mode, BoardPanelResult &result) {
    appendFrames(run, result);
    result.fields.emplace_back("tr5_mb2", "EC mode", "EC[bank=0x04 reg=0x00]",
                               mode < 0 ? "Not captured" : std::to_string(mode));
    for (std::size_t channel = 0; channel < 2; ++channel) {
        const auto raw = simulation.storedWord(channel);
        result.fields.emplace_back("tr5_mb2", channel == 0 ? "VCore0 stored word" : "VCore1 stored word",
            registerValue(simulation.address(channel), raw, true), std::to_string(raw));
    }
    appendTr5BeforeRefreshDisplay(inputs, result);
    for (const auto &entry : phases) {
        if (entry.phase == run.pendingWrite.phase) {
            const auto position = "VCore" + std::to_string(run.pendingWrite.channel) + " " + entry.name;
            result.fields.emplace_back("tr5_mb2", "Pending load-line write", position, "Waiting for EC");
        }
    }
    result.detail = "Waiting for EC during load-line Apply";
}
}

Tr5LoadlineSimulation::Tr5LoadlineSimulation(Tr5Board board, std::uint8_t probe6cStatus,
                                             const std::array<Tr5LoadlineDevice, 2> &devices)
    : board_(board), addresses_{{0x88, 0xa0}}, devices_(devices) {
    if ((probe6cStatus & 0x1f) == 0) addresses_ = {{0xac, 0xb0}};
}

void Tr5LoadlineSimulation::setWriteStatuses(const capture_json::Json &statuses) {
    using namespace capture_json;
    check(statuses.kind == Json::Object, "Expected load-line command statuses by channel");
    decltype(writePolls_) captured{};
    for (const auto &lane : statuses.members) {
        check(lane.first == "0" || lane.first == "1", "Unknown load-line status channel");
        check(lane.second.kind == Json::Object, "Expected page/word load-line statuses");
        auto &polls = captured[lane.first == "0" ? 0 : 1];
        for (const auto &command : lane.second.members) {
            check(command.first == "page" || command.first == "word", "Unknown load-line status command");
            polls[command.first == "page" ? 0 : 1] = decodeWritePoll(command.second);
        }
    }
    writePolls_ = captured;
}

void Tr5LoadlineSimulation::transfer(std::size_t channel, bool write, std::uint16_t value,
                                     Tr5LoadlineResult &result, int pendingAddress, Tr5LoadlineWritePhase wait) {
    auto &device = devices_[channel];
    const auto address = addresses_[channel];
    auto &log = result.transfers;
    if (wait == Phase::Stop) return;
    log.push_back({Tr5LoadlineOp::StopEc, 4, 0, 0, true});
    if (wait == Phase::Page) return;
    const auto &polls = writePolls_[channel];
    const unsigned pageSubmissions = write ? polls[0].submissions : 1;
    for (unsigned attempt = 0; attempt < pageSubmissions; ++attempt)
        log.push_back({Tr5LoadlineOp::SelectPage, address, 0, 0, true});
    if (write && !polls[0].returned) {
        result.pendingWrite.channel = channel;
        result.pendingWrite.phase = Phase::PageStatus;
        return;
    }
    if (wait == Phase::PageStatus || wait == Phase::Word) return;
    if (!write && address == pendingAddress) {
        result.pendingAddress = address;
        return;
    }
    if (write) {
        for (unsigned attempt = 0; attempt < polls[1].submissions; ++attempt)
            log.push_back({Tr5LoadlineOp::WriteWord, address, 0x28, value, device.acceptsWordWrite});
        if (device.acceptsWordWrite) device.rawWord = value;
        if (!polls[1].returned) {
            result.pendingWrite.channel = channel;
            result.pendingWrite.phase = Phase::WordStatus;
            return;
        }
        if (wait == Phase::WordStatus || wait == Phase::Restore) return;
    } else {
        auto &reading = result.readings[channel];
        reading.address = address;
        reading.available = device.readable;
        if (device.readable) {
            reading.rawWord = device.rawWord;
            reading.level = tr5LoadlineLevel(device.rawWord);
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
                                                    const std::string &vcore1Text, Tr5LoadlineWriteWait wait) {
    Tr5LoadlineResult result;
    if (board_ == Tr5Board::Unsupported) return result;
    result.supported = true;
    const std::string *texts[] = {&vcore0Text, &vcore1Text};
    for (std::size_t channel = 0; channel < devices_.size(); ++channel) {
        if (texts[channel]->empty()) continue;
        const auto phase = channel == wait.channel ? wait.phase : Tr5LoadlineWritePhase::None;
        transfer(channel, true, tr5LoadlineWord(*texts[channel]), result, -1, phase);
        if (result.pendingWrite.phase != Phase::None) return result;
        if (phase != Phase::None) {
            result.pendingWrite = wait;
            return result;
        }
    }
    // legacy_quirk: tr5_second_apply_unconditional_notice. Empty or rejected writes still show Applied!.
    result.appliedNotice = true;
    return result;
}

Tr5LoadlineResult Tr5LoadlineSimulation::apply(const std::string &vcore0Text,
                                              const std::string &vcore1Text) {
    auto result = writeEdits(vcore0Text, vcore1Text);
    if (result.appliedNotice) readBoth(result);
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
    Tr5LoadlineWriteWait wait;
    if (inputs.has("write_wait")) {
        check(result.action == "loadline-apply", "A write wait requires load-line Apply");
        wait = parseWriteWait(inputs.at("write_wait"));
        if (!edits)
            check(!(wait.channel == 0 ? result.vcore0Input : result.vcore1Input).empty(),
                  "An empty load-line edit has no write to wait for");
    }
    int initialMode = -1;
    if (inputs.has("initial_ec_mode")) {
        check(result.action == "loadline-apply", "An initial EC write mode requires load-line Apply");
        initialMode = static_cast<int>(uint(inputs.at("initial_ec_mode"), 255));
    }
    if (inputs.has("write_statuses")) {
        check(result.action == "loadline-apply", "Write completion statuses require load-line Apply");
        simulation.setWriteStatuses(inputs.at("write_statuses"));
    }
    Tr5LoadlineResult run;
    if (edits || action == "loadline-apply")
        run = simulation.writeEdits(result.vcore0Input, result.vcore1Input, wait);
    for (const auto &op : run.transfers) {
        if (op.kind != Tr5LoadlineOp::WriteWord) continue;
        const bool first = op.address == simulation.address(0);
        result.fields.emplace_back(first ? "lineEdit_8" : "lineEdit_13",
            first ? "VCore0 LL write" : "VCore1 LL write", registerValue(op.address, op.value, true),
            op.completed ? "Accepted by simulation" : "Rejected by simulation");
    }
    if (run.pendingWrite.phase != Phase::None || inputs.has("prior_edits")) {
        check(result.action == "loadline-apply", "Edit texts require load-line Apply");
        appendEditTexts(inputs, result);
    }
    if (run.pendingWrite.phase != Phase::None) {
        appendWriteWait(inputs, simulation, run, ecModeAfter(run, initialMode), result);
        return;
    }
    if (inputs.has("write_statuses")) appendFrames(run, result);
    if (initialMode >= 0)
        result.fields.emplace_back("tr5_mb2", "EC mode at dialog", "EC[bank=0x04 reg=0x00]",
                                   std::to_string(ecModeAfter(run, initialMode)));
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
