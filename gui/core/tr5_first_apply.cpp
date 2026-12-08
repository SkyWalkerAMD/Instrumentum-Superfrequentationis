// SPDX-License-Identifier: GPL-2.0-only
#include "tr5_first_apply.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"
#include "tr5_first_enable.h"
#include "tr5_full_refresh.h"
#include <algorithm>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
constexpr std::uint8_t selectorRegs[] = {7, 8, 5, 9, 10};
constexpr std::uint8_t enableRegs[] = {0x58, 0x5c, 0x59, 0x5d};
struct PendingEnable { std::uint8_t reg; };

void writeSelectorWord(Tr5FirstApplyBus &bus, std::uint8_t selector, std::uint8_t firstReg, std::uint16_t value,
                       std::uint8_t command) {
    bus.write(4, 2, selector);
    bus.write(4, firstReg, static_cast<std::uint8_t>(value >> 8));
    bus.write(4, static_cast<std::uint8_t>(firstReg + 1), static_cast<std::uint8_t>(value));
    bus.write(4, 3, command);
}

std::string hexValue(unsigned value, int width) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0x" << std::hex << std::setfill('0') << std::setw(width) << value;
    return out.str();
}

std::string rawTransfer(const Tr5FirstEcTransfer &op) {
    if (op.smb) return "SMB[" + hexValue(op.bank, 2) + " cmd=" + hexValue(op.reg, 2) + "]=" + hexValue(op.value, 2);
    return "EC[bank=" + hexValue(op.bank, 2) + " reg=" + hexValue(op.reg, 2) + "]=" + hexValue(op.value, 2);
}

bool boolean(const capture_json::Json &value) {
    capture_json::check(value.kind == capture_json::Json::Boolean, "Expected Boolean first-Apply option");
    return value.text == "true";
}

void applyEdits(const std::map<std::string, std::string> &edits, Tr5FirstEdits &target) {
    for (const auto &entry : edits) {
        const auto it = target.fields.find(entry.first);
        capture_json::check(it != target.fields.end(), "Unavailable first-Apply edit control");
        it->second = entry.second;
    }
}
}

const std::vector<Tr5FirstControl> &tr5FirstControls() {
    using Source = Tr5FirstSource;
    // UI order comes from the three corresponding layouts (labels, values, edits).
    static const std::vector<Tr5FirstControl> controls{
        {"lineEdit", "Vcore0", "label_8", Source::Voltage, 0, nullptr},
        {"lineEdit_2", "VSOC", "label_9", Source::Voltage, 1, nullptr},
        {"lineEdit_3", "VDDIO", "label_10", Source::Voltage, 3, nullptr},
        {"lineEdit_4", "1.8VPLL", "label_11", Source::Smb, 2, nullptr},
        {"lineEdit_5", "Vcore1", "label_12", Source::Voltage, 2, nullptr},
        {"lineEdit_7", "MC Volt", "label_14", Source::McVolt, 4, nullptr},
        {"lineEdit_12", "C1V0", "label_25", Source::Smb, 1, nullptr},
        {"lineEdit_17", "TMC", "label_35", Source::Tmc, 0, nullptr},
        {"lineEdit_20", "Core0 Offset", "label_40", Source::Offset, 0, "lineEdit"},
        {"lineEdit_21", "Soc Offset", "label_42", Source::Offset, 1, "lineEdit_2"},
        {"lineEdit_22", "Misc Offset", "label_47", Source::Offset, 3, "lineEdit_2"},
        {"lineEdit_23", "Core1 Offset", "label_48", Source::Offset, 2, "lineEdit_2"}
    };
    return controls;
}

Tr5FirstApplyBus::Tr5FirstApplyBus(const std::array<std::uint8_t,5> &selector0,
                                   const std::array<std::uint8_t,4> &enableEc, bool acceptsWrites)
    : acceptsWrites_(acceptsWrites) {
    seedSelector(0, {selector0.begin(), selector0.end()});
    for (std::size_t i = 0; i < enableEc.size(); ++i) bank2_[enableRegs[i]] = enableEc[i];
}

void Tr5FirstApplyBus::seedSelector(std::uint8_t index, const std::vector<std::uint8_t> &bytes) {
    capture_json::check(index <= 4 && bytes.size() == (index == 4 ? 3u : 5u),
                        "Expected five EC bytes for voltage selectors or three for MC Volt");
    auto &registers = selectors_[index];
    for (std::size_t i = 0; i < bytes.size(); ++i) registers[selectorRegs[i]] = bytes[i];
}
void Tr5FirstApplyBus::seedSmb(std::uint8_t command, std::uint8_t value) {
    capture_json::check(command == 1 || command == 2, "Unknown first-Apply SMB command");
    smb_[command] = value;
}
void Tr5FirstApplyBus::seedTmc(std::uint8_t high, std::uint8_t low) {
    bank3_[0x6e] = high;
    bank3_[0x6f] = low;
    tmcState_ = {};
    tmcState_.available = true;
    tmcState_.initialWord = tmcState_.storedWord = static_cast<std::uint16_t>((high << 8) | low);
}
void Tr5FirstApplyBus::readTmcGrid(const std::array<std::uint8_t,2> *replies, int waitingAt) {
    capture_json::check(tmcState_.available, "TMC grid observation requires the two initial EC bytes");
    capture_json::check(waitingAt >= -1 && waitingAt <= 255, "Invalid pending grid address");
    // New RW ECRAM window, bank text 3. Project only cells 6e and 6f of its grid.
    tmcState_.gridRead = false;
    tmcState_.gridWaitAt = waitingAt;
    tmcState_.gridHighText.clear();
    tmcState_.gridLowText.clear();
    std::array<std::string,2> cells;
    for (unsigned i = 0; i < 2; ++i) {
        const auto reg = static_cast<std::uint8_t>(0x6e + i);
        if (waitingAt >= 0 && reg >= waitingAt) break;
        const auto value = replies ? replies->at(i) : bank3_.at(reg);
        transfers.push_back({false, 3, reg, value, true, false});
        std::ostringstream cell;
        cell.imbue(std::locale::classic());
        cell << "0x" << std::hex << std::uppercase << std::setw(2) << std::setfill('0') << unsigned(value);
        cells[i] = cell.str();
    }
    // QTextBrowser::setText is reached only after all 256 addresses complete.
    if (waitingAt >= 0) return;
    tmcState_.gridHighText = cells[0];
    tmcState_.gridLowText = cells[1];
    tmcState_.gridRead = true;
}
bool Tr5FirstApplyBus::hasSelector(std::uint8_t index) const { return selectors_.count(index) != 0; }
bool Tr5FirstApplyBus::hasSmb(std::uint8_t command) const { return smb_.count(command) != 0; }
bool Tr5FirstApplyBus::hasControl(const Tr5FirstControl &control) const {
    if (control.source == Tr5FirstSource::Tmc) return !bank3_.empty();
    if (control.source == Tr5FirstSource::Smb) return hasSmb(control.target);
    return hasSelector(control.target);
}
std::uint8_t Tr5FirstApplyBus::readSmb(std::uint8_t command) {
    capture_json::check(hasSmb(command), "Missing SMB read byte");
    if (waitSmb_ == command) throw Tr5RefreshSmbPending{command};
    const auto value = smb_.at(command);
    transfers.push_back({false, 0x22, command, value, true, true});
    return value;
}
void Tr5FirstApplyBus::writeSmb(std::uint8_t command, std::uint8_t value) {
    capture_json::check(hasSmb(command), "Missing SMB device state");
    transfers.push_back({true, 0x22, command, value, acceptsWrites_, true});
    if (acceptsWrites_) smb_.at(command) = value;
}

std::uint8_t Tr5FirstApplyBus::read(std::uint8_t bank, std::uint8_t reg) {
    capture_json::check(bank == 2 || bank == 4, "Unavailable EC bank");
    if (bank == 2 && waitBeforeNotice == reg) throw PendingEnable{reg};
    if (bank == 4 && waitSelector_ == selected_ && waitReg_ == reg)
        throw Tr5RefreshRailPending{selected_, reg};
    const auto &registers = bank == 2 ? bank2_ : selectors_.at(selected_);
    capture_json::check(registers.count(reg) != 0, "Missing EC read byte");
    const auto value = registers.at(reg);
    transfers.push_back({false, bank, reg, value, true, false});
    return value;
}

void Tr5FirstApplyBus::write(std::uint8_t bank, std::uint8_t reg, std::uint8_t value) {
    if (bank == 2 && reg == enableWrite.reg) {
        enableWrite.reached = true;
        enableWrite.value = value;
        enableWrite.transferIndex = transfers.size();
        if (enableWrite.readyStatus < 0) throw PendingEnable{reg};
    }
    if (bank == 4 && reg == 2) {
        // The capture models a working address selector even if device data writes are refused.
        capture_json::check(hasSelector(value), "Missing selected EC register set");
        transfers.push_back({true, bank, reg, value, true, false});
        selected_ = value;
        return;
    }
    const bool tmc = bank == 3 && (reg == 0x6e || reg == 0x6f);
    const bool accepted = acceptsWrites_ && !(bank == 2 && rejectedEnable_[reg]) &&
                          !(tmc && rejectedTmc_[reg - 0x6e]);
    transfers.push_back({true, bank, reg, value, accepted, false});
    if ((bank == 4 && reg == 3) || (bank == 0 && reg == 0x28)) return;
    capture_json::check(bank == 2 || bank == 3 || bank == 4, "Unavailable EC bank");
    auto &registers = bank == 2 ? bank2_ : bank == 3 ? bank3_ : selectors_.at(selected_);
    capture_json::check(registers.count(reg) != 0, "Missing original EC write target");
    if (accepted) registers.at(reg) = value;
    if (tmc) {
        tmcState_.requested = true;
        if (reg == 0x6e) {
            tmcState_.requestedWord = static_cast<std::uint16_t>(value << 8);
            tmcState_.highAccepted = accepted;
        } else {
            tmcState_.requestedWord = static_cast<std::uint16_t>((tmcState_.requestedWord & 0xff00) | value);
            tmcState_.lowAccepted = accepted;
        }
        tmcState_.storedWord = static_cast<std::uint16_t>((bank3_.at(0x6e) << 8) | bank3_.at(0x6f));
    }
}

void Tr5FirstApplyBus::rejectEnableWrite(std::uint8_t reg) {
    capture_json::check(std::find(std::begin(enableRegs), std::end(enableRegs), reg) != std::end(enableRegs) &&
                        !rejectedEnable_[reg], "Expected distinct original Enable write registers");
    rejectedEnable_[reg] = true;
}

void Tr5FirstApplyBus::rejectTmcWrite(std::uint8_t reg) {
    capture_json::check(tmcState_.available && (reg == 0x6e || reg == 0x6f) && !rejectedTmc_[reg - 0x6e],
                        "Expected distinct TMC write registers 110 and 111 with initial EC bytes");
    rejectedTmc_[reg - 0x6e] = true;
}
void Tr5FirstApplyBus::waitOnRefreshRail(std::uint8_t selector, std::uint8_t reg) {
    waitSelector_ = selector;
    waitReg_ = reg;
}
void Tr5FirstApplyBus::waitOnRefreshSmb(std::uint8_t command) { waitSmb_ = command; }

namespace {
std::int64_t signed32(std::uint32_t value) {
    return value <= INT32_MAX ? value : static_cast<std::int64_t>(value) - INT64_C(4294967296);
}

void writeField(Tr5FirstApplyBus &bus, const Tr5FirstControl &control, const std::string &text) {
    using Source = Tr5FirstSource;
    if (control.source == Source::Offset) {
        writeSelectorWord(bus, control.target, 9, static_cast<std::uint16_t>(boardQtEditNumber(text, true) / 5), 2);
        return;
    }
    const auto value = static_cast<std::uint32_t>(boardQtEditNumber(text, false));
    if (control.source == Source::Voltage) {
        writeSelectorWord(bus, control.target, 7, static_cast<std::uint16_t>((value - 245u) / 5u), 1);
    } else if (control.source == Source::McVolt) {
        // cvtsi2sd takes the signed EBX, then divides by exactly 125/32.
        writeSelectorWord(bus, control.target, 7, static_cast<std::uint16_t>(signed32(value) * 32 / 125), 1);
    } else if (control.source == Source::Tmc) {
        const auto word = static_cast<std::uint16_t>(std::uint64_t(value) * 4 / 25);
        bus.write(3, 0x6e, static_cast<std::uint8_t>(word >> 8));
        bus.write(3, 0x6f, static_cast<std::uint8_t>(word));
    } else {
        if (control.target == 2) bus.write(0, 0x28, 0);
        const unsigned base = control.target == 2 ? 1800 : 1000, step = control.target == 2 ? 10 : 5;
        // Comparison is signed; subtraction and division are unsigned. The word is narrowed at the call.
        const unsigned encoded = signed32(value) >= base ? (value - base) / step : (0x80u | ((base - value) / step));
        bus.writeSmb(control.target, static_cast<std::uint8_t>(encoded));
    }
}

Tr5FirstApplyResult runFields(Tr5FirstApplyBus &bus, const std::map<std::string,std::string> &edits,
                              bool checked, bool partialRefresh) {
    Tr5FirstApplyResult result;
    const auto &controls = tr5FirstControls();
    const unsigned writeOrder[] = {0,1,2,4,5,3,6,7,8,9,10,11};
    for (unsigned index : writeOrder) {
        const auto &control = controls[index];
        const auto edit = edits.find(control.control);
        if (edit == edits.end() || edit->second.empty()) continue;
        const auto blocker = control.blocker ? edits.find(control.blocker) : edits.end();
        if (blocker != edits.end() && !blocker->second.empty()) continue;
        writeField(bus, control, edit->second);
        result.transferControls.resize(bus.transfers.size(), control.control);
    }
    result.editEnd = bus.transfers.size();
    try {
        applyTr5FirstEnable(bus, checked);
    } catch (const PendingEnable &pending) {
        result.waitingOn = pending.reg;
        result.noticeAfter = bus.transfers.size();
        result.transferControls.resize(result.noticeAfter, "checkBox");
        return result;
    }
    result.noticeAfter = bus.transfers.size(); // Write / Applied! precedes the native refresh call.
    result.noticeShown = true;
    result.transferControls.resize(result.noticeAfter, "checkBox");
    if (partialRefresh) {
        readTr5RefreshRails(bus, result);
        readTr5RefreshEnable(bus, result);
    }
    return result;
}
}

void readTr5RefreshRails(Tr5FirstApplyBus &bus, Tr5FirstApplyResult &result) {
    for (std::uint8_t index = 0; index <= 4; ++index) {
        if (!bus.hasSelector(index)) continue;
        bus.write(4, 2, index);
        std::array<std::uint8_t,5> replies{};
        const unsigned count = index == 4 ? 3 : 5;
        for (unsigned i = 0; i < count; ++i) replies[i] = bus.read(4, selectorRegs[i]);
        if (index < 4) result.rails[index] = decodeTr5Selector0(replies);
        else {
            result.mcRaw = static_cast<std::uint16_t>((replies[0] << 8) | replies[1]);
            result.mcMode = replies[2];
        }
    }
    if (bus.hasSmb(1) || bus.hasSmb(2)) {
        bus.write(0, 0x28, 0);
        constexpr std::uint8_t commands[] = {1, 2};
        for (const auto command : commands) {
            if (bus.hasSmb(command)) result.smb[command] = bus.readSmb(command);
        }
    }
    static_cast<Tr5Selector0Reading &>(result) = result.rails.at(0);
}

void readTr5RefreshEnable(Tr5FirstApplyBus &bus, Tr5FirstApplyResult &result) {
    if (bus.waitDuringRefresh == 0x5d) {
        result.waitingOn = 0x5d;
        return;
    }
    if (bus.enableReadback >= 0) {
        result.enableByte = static_cast<std::uint8_t>(bus.enableReadback);
        bus.transfers.push_back({false, 2, 0x5d, result.enableByte, true, false});
    } else result.enableByte = bus.read(2, 0x5d);
    result.gotEnable = true;
}

BoardPanelField tr5RefreshControlField(const Tr5FirstControl &control, const Tr5FirstApplyResult &run) {
    using Source = Tr5FirstSource;
    unsigned displayed = 0;
    std::string raw;
    if (control.source == Source::Voltage || control.source == Source::Offset) {
        const auto &rail = run.rails.at(control.target);
        if (control.source == Source::Voltage) {
            raw = hexValue(rail.rawVcore, 4) + " mode=" + hexValue(rail.mode, 2);
            displayed = rail.vcoreDisplay;
        } else {
            raw = hexValue(rail.rawOffset, 4);
            displayed = rail.offsetDisplay;
        }
    } else if (control.source == Source::McVolt) {
        raw = hexValue(run.mcRaw,4) + " mode=" + hexValue(run.mcMode,2);
        displayed = run.mcMode == 2 || run.mcMode == 3 ? 1100 : unsigned(run.mcRaw) * 125 / 32;
    } else if (control.source == Source::Tmc) {
        // The original refresh loads immediate 0x960 for label_35.
        return {control.readbackControl, control.label, "refresh constant 0x0960", "2400"};
    } else {
        const auto value = run.smb.at(control.target);
        const int magnitude = value & 0x7f, delta = (value & 0x80) ? -magnitude : magnitude;
        const int base = control.target == 2 ? 1800 : 1000, step = control.target == 2 ? 10 : 5;
        return {control.readbackControl, control.label, hexValue(value,2), std::to_string(base + step * delta)};
    }
    return {control.readbackControl, control.label, raw, std::to_string(displayed)};
}

Tr5FirstApplyResult runTr5FirstApply(Tr5FirstApplyBus &bus, const std::string &vcore,
                                    const std::string &offset, bool checked) {
    return runFields(bus, {{"lineEdit",vcore},{"lineEdit_20",offset}}, checked, true);
}

Tr5FirstApplyBus makeTr5RefreshBus(const capture_json::Json &inputs) {
    using namespace capture_json;
    const auto &selector = inputs.at("ec_selector0");
    check(selector.kind == Json::Array && selector.items.size() == 5, "Expected five EC selector-0 bytes");
    std::array<std::uint8_t,5> selector0{};
    for (std::size_t i = 0; i < selector0.size(); ++i)
        selector0[i] = static_cast<std::uint8_t>(uint(selector.items[i], 255));
    const auto &enableEc = inputs.at("enable_ec");
    const char *const keys[] = {"58", "5c", "59", "5d"};
    check(enableEc.kind == Json::Object && enableEc.members.size() == 4, "Expected four Enable EC registers");
    std::array<std::uint8_t,4> enable{};
    for (std::size_t i = 0; i < enable.size(); ++i)
        enable[i] = static_cast<std::uint8_t>(uint(enableEc.at(keys[i]), 255));
    const bool accepts = !inputs.has("accepts_writes") || boolean(inputs.at("accepts_writes"));
    Tr5FirstApplyBus bus(selector0, enable, accepts);
    if (inputs.has("enable_readback")) bus.enableReadback = static_cast<int>(uint(inputs.at("enable_readback"),255));
    if (inputs.has("enable_wait")) {
        const auto &waiting = inputs.at("enable_wait");
        check(waiting.kind == Json::Object && waiting.members.size() == 2, "Expected Enable wait phase and register");
        const auto &phase = waiting.at("phase");
        const auto reg = static_cast<std::uint8_t>(uint(waiting.at("reg"),255));
        if (equals(phase, Json::String, "apply")) {
            check(std::find(std::begin(enableRegs),std::end(enableRegs),reg) != std::end(enableRegs),
                  "Unknown Enable input register for pending read");
            bus.waitBeforeNotice = reg;
        } else {
            check(equals(phase, Json::String, "refresh") && reg == 0x5d, "Unknown Enable refresh register for pending read");
            bus.waitDuringRefresh = reg;
        }
    }
    if (inputs.has("ec_selectors")) {
        const auto &groups = inputs.at("ec_selectors");
        check(groups.kind == Json::Object, "Expected EC selector numbers as keys");
        for (const auto &item : groups.members) {
            check(item.first.size() == 1 && item.first[0] >= '1' && item.first[0] <= '4',
                  "Expected an additional EC selector from 1 to 4");
            const auto index = static_cast<std::uint8_t>(item.first[0] - '0');
            check(item.second.kind == Json::Array && item.second.items.size() == (index == 4 ? 3u : 5u),
                  "Unexpected EC selector reply count");
            std::vector<std::uint8_t> bytes;
            for (const auto &byte : item.second.items) bytes.push_back(static_cast<std::uint8_t>(uint(byte, 255)));
            bus.seedSelector(index,bytes);
        }
    }
    if (inputs.has("smb_22")) {
        const auto &commands = inputs.at("smb_22");
        check(commands.kind == Json::Object, "Expected SMB commands as keys");
        for (const auto &item : commands.members) {
            check(item.first == "1" || item.first == "2", "Unknown original SMB command");
            bus.seedSmb(static_cast<std::uint8_t>(item.first[0] - '0'),
                        static_cast<std::uint8_t>(uint(item.second,255)));
        }
    }
    if (inputs.has("ec_tmc")) {
        const auto &tmc = inputs.at("ec_tmc");
        check(tmc.kind == Json::Array && tmc.items.size() == 2, "Expected EC TMC register bytes 6e and 6f");
        bus.seedTmc(static_cast<std::uint8_t>(uint(tmc.items[0],255)), static_cast<std::uint8_t>(uint(tmc.items[1],255)));
    }
    if (inputs.has("reject_enable_writes")) {
        const auto &reject = inputs.at("reject_enable_writes");
        check(reject.kind == Json::Array && reject.items.size() <= 4, "Expected up to four rejected Enable registers");
        for (const auto &item : reject.items) bus.rejectEnableWrite(static_cast<std::uint8_t>(uint(item, 255)));
    }
    if (inputs.has("reject_tmc_writes")) {
        const auto &reject = inputs.at("reject_tmc_writes");
        check(reject.kind == Json::Array && reject.items.size() <= 2, "Expected at most two rejected TMC registers");
        for (const auto &item : reject.items) bus.rejectTmcWrite(static_cast<std::uint8_t>(uint(item,255)));
    }
    return bus;
}

void decodeTr5FirstApply(const capture_json::Json &inputs, BoardPanelResult &result,
                         const Tr5FirstEdits *overrides) {
    using namespace capture_json;
    auto bus = makeTr5RefreshBus(inputs);
    if (inputs.has("enable_write_capture"))
        bus.enableWrite.configure(inputs.at("enable_write_capture"));
    const auto &fileEdits = inputs.at("edits");
    check(fileEdits.kind == Json::Object, "Expected original QLineEdit names and text");
    Tr5FirstEdits actual;
    actual.checked = boolean(inputs.at("checked")) ? 1 : 0;
    if (bus.enableWrite.reg >= 0) {
        check(actual.checked || (bus.enableWrite.reg != 0x58 && bus.enableWrite.reg != 0x5c),
              "Unchecked first Apply does not attempt this captured Enable write");
        check(bus.waitBeforeNotice < 0, "An incomplete Enable read precedes every captured Enable write");
        check(bus.enableWrite.readyStatus >= 0 || bus.waitDuringRefresh < 0,
              "A pending Enable write cannot reach an observed refresh wait");
    }
    actual.readTmcGrid = inputs.has("tmc_grid_read") && boolean(inputs.at("tmc_grid_read")) ? 1 : 0;
    std::array<std::uint8_t,2> gridReplies{};
    const bool hasGridReplies = inputs.has("tmc_grid_bytes");
    int gridWaitAt = -1;
    if (inputs.has("tmc_grid_wait_at")) {
        check(bus.tmcState().available, "TMC grid wait requires the two initial EC bytes");
        gridWaitAt = static_cast<int>(uint(inputs.at("tmc_grid_wait_at"),255));
    }
    if (hasGridReplies) {
        const auto &bytes = inputs.at("tmc_grid_bytes");
        check(bus.tmcState().available && bytes.kind == Json::Array && bytes.items.size() == 2,
              "Expected two independent grid replies for captured TMC registers");
        for (std::size_t i = 0; i < gridReplies.size(); ++i)
            gridReplies[i] = static_cast<std::uint8_t>(uint(bytes.items[i],255));
    }
    for (const auto &control : tr5FirstControls())
        if (bus.hasControl(control)) actual.fields.emplace(control.control, "");
    for (const auto &entry : fileEdits.members) {
        check(entry.second.kind == Json::String, "Expected first-Apply edit text");
        check(actual.fields.count(entry.first) != 0, "Unavailable first-Apply edit control");
        actual.fields[entry.first] = entry.second.text;
    }
    if (overrides) {
        check(overrides->checked >= -1 && overrides->checked <= 1, "Invalid first-Apply checkbox state");
        if (overrides->checked != -1) actual.checked = overrides->checked;
        check(overrides->readTmcGrid >= -1 && overrides->readTmcGrid <= 1, "Invalid TMC grid request");
        if (overrides->readTmcGrid != -1) actual.readTmcGrid = overrides->readTmcGrid;
        applyEdits(overrides->fields, actual);
    }
    check(!actual.readTmcGrid || bus.tmcState().available, "TMC grid observation requires the two initial EC bytes");
    const bool fullRefresh = inputs.has("full_refresh");
    const auto run = runFields(bus, actual.fields, actual.checked != 0, !fullRefresh);
    result.panel = "tr5_mb2";
    result.firstEdits = actual;
    result.tmcState = bus.tmcState();
    for (std::size_t i = 0; i < run.noticeAfter; ++i) {
        if (bus.enableWrite.reached && bus.enableWrite.transferIndex == i)
            bus.enableWrite.appendWire(result);
        const auto &op = bus.transfers[i];
        const char *label = op.smb ? (op.write ? "SMB write" : "SMB read") : (op.write ? "EC write" : "EC read");
        result.fields.emplace_back(run.transferControls[i], label, rawTransfer(op),
            op.write ? (op.accepted ? "Accepted by simulation" : "Rejected by simulation") : std::to_string(op.value));
    }
    const bool writePending = bus.enableWrite.reached && bus.enableWrite.readyStatus < 0;
    if (writePending) bus.enableWrite.appendWire(result);
    if (bus.enableWrite.reg >= 0) {
        if (!bus.enableWrite.reached)
            result.fields.emplace_back("checkBox", "Enable write capture inactive",
                                       hexValue(static_cast<unsigned>(bus.enableWrite.reg), 2),
                                       "Edited checkbox skips this register");
        for (const auto reg : enableRegs)
            result.fields.emplace_back("enable_bank2_" + hexValue(reg, 2).substr(2), "Stored Enable byte",
                                       hexValue(reg, 2), std::to_string(bus.storedEnable(reg)));
    }
    if (run.noticeShown) result.fields.emplace_back("pushButton", "Write", "", "Applied!");
    if (run.noticeShown && fullRefresh) {
        appendTr5FullRefresh(inputs, bus, result);
    } else {
        if (run.noticeShown) {
            for (const auto &control : tr5FirstControls())
                if (bus.hasControl(control)) result.fields.push_back(tr5RefreshControlField(control, run));
        }
        if (run.gotEnable) {
            result.firstEnableReadback = (run.enableByte & 8) ? 1 : 0;
            result.fields.emplace_back("checkBox", "Enable", rawTransfer(bus.transfers.back()),
                                       result.firstEnableReadback ? "true" : "false");
        } else if (writePending) {
            result.firstEnableReadback = -1;
            result.detail = "Waiting for the Enable write input buffer before Applied!";
            if (fullRefresh) appendTr5BeforeRefreshDisplay(inputs, result);
        } else {
            result.firstEnableReadback = -1;
            result.detail = run.noticeShown ? "Waiting for Enable readback after Applied!" : "Waiting for Enable data before Applied!";
            result.fields.emplace_back("checkBox", "Pending EC read", "EC[bank=0x02 reg=" +
                                       hexValue(static_cast<unsigned>(run.waitingOn),2) + "]", "Waiting for data");
        }
    }
    if (actual.readTmcGrid && result.firstEnableReadback >= 0) {
        bus.readTmcGrid(hasGridReplies ? &gridReplies : nullptr, gridWaitAt);
        result.tmcState = bus.tmcState();
    }
}
} }
