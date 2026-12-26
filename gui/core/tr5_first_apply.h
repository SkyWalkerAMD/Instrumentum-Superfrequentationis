// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_panel.h"
#include "board_tr5.h"
#include "tr5_first_enable.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace octool { namespace core {
namespace capture_json { struct Json; }

enum class Tr5FirstSource { Voltage, Offset, McVolt, Smb, Tmc };
struct Tr5FirstControl {
    const char *control, *label, *readbackControl;
    Tr5FirstSource source;
    std::uint8_t target;
    const char *blocker;
};
const std::vector<Tr5FirstControl> &tr5FirstControls();

struct Tr5FirstEcTransfer {
    bool write;
    std::uint8_t bank, reg, value;
    bool accepted;
    bool smb;
};
struct Tr5RefreshRailPending { std::uint8_t selector, reg; };
struct Tr5RefreshSmbPending { std::uint8_t command; };

// State for the recovered EC accesses of tr5_mb2::on_pushButton_clicked.
// Selector 0 bytes are in refresh order 7,8,5,9,10. Enable bytes are
// registers 58,5c,59,5d of bank 2 in that order (hexadecimal addresses).
class Tr5FirstApplyBus {
public:
    Tr5FirstApplyBus(const std::array<std::uint8_t, 5> &selector0,
                     const std::array<std::uint8_t, 4> &enableEc, bool acceptsWrites = true);
    std::uint8_t read(std::uint8_t bank, std::uint8_t reg);
    void write(std::uint8_t bank, std::uint8_t reg, std::uint8_t value);
    void rejectEnableWrite(std::uint8_t reg);
    std::uint8_t storedEnable(std::uint8_t reg) const { return bank2_.at(reg); }
    Tr5EnableWriteObservation enableWrite;
    void rejectTmcWrite(std::uint8_t reg);
    void waitOnRefreshRail(std::uint8_t selector, std::uint8_t reg);
    void waitOnRefreshSmb(std::uint8_t command);
    void seedSelector(std::uint8_t index, const std::vector<std::uint8_t> &bytes);
    void seedSmb(std::uint8_t command, std::uint8_t value);
    void seedTmc(std::uint8_t high, std::uint8_t low);
    const Tr5TmcState &tmcState() const { return tmcState_; }
    void readTmcGrid(const std::array<std::uint8_t,2> *replies = nullptr, int waitingAt = -1);
    bool hasControl(const Tr5FirstControl &control) const;
    bool hasSelector(std::uint8_t index) const;
    bool hasSmb(std::uint8_t command) const;
    std::uint8_t readSmb(std::uint8_t command);
    void writeSmb(std::uint8_t command, std::uint8_t value);
    // A negative value means the capture supplies no override / no pending read.
    int enableReadback = -1, waitBeforeNotice = -1, waitDuringRefresh = -1;
    std::vector<Tr5FirstEcTransfer> transfers;
private:
    std::map<std::uint8_t, std::map<std::uint8_t,std::uint8_t>> selectors_;
    std::map<std::uint8_t,std::uint8_t> bank2_, bank3_, smb_;
    std::uint8_t selected_ = 0;
    std::array<bool, 256> rejectedEnable_{};
    std::array<bool, 2> rejectedTmc_{};
    Tr5TmcState tmcState_;
    int waitSelector_ = -1, waitReg_ = -1, waitSmb_ = -1;
    bool acceptsWrites_;
};

struct Tr5FirstApplyResult : Tr5Selector0Reading {
    std::size_t editEnd = 0, noticeAfter = 0;
    std::uint8_t enableByte = 0;
    bool noticeShown = false, gotEnable = false;
    int waitingOn = -1;
    std::map<std::uint8_t,Tr5Selector0Reading> rails;
    std::map<std::uint8_t,std::uint8_t> smb;
    std::uint16_t mcRaw = 0;
    std::uint8_t mcMode = 0;
    std::vector<const char *> transferControls;
};
Tr5FirstApplyBus makeTr5RefreshBus(const capture_json::Json &inputs);
void readTr5RefreshRails(Tr5FirstApplyBus &bus, Tr5FirstApplyResult &result);
void readTr5RefreshEnable(Tr5FirstApplyBus &bus, Tr5FirstApplyResult &result);
BoardPanelField tr5RefreshControlField(const Tr5FirstControl &control, const Tr5FirstApplyResult &result);
Tr5FirstApplyResult runTr5FirstApply(Tr5FirstApplyBus &bus, const std::string &vcore,
                                    const std::string &offset, bool checked);
void decodeTr5FirstApply(const capture_json::Json &inputs, BoardPanelResult &result,
                         const Tr5FirstEdits *overrides = nullptr);
} }
