// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "board_tr5.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;
struct BoardPanelField;

struct Tr5LoadlineDevice {
    std::uint16_t rawWord;
    bool readable, acceptsWordWrite;
    explicit Tr5LoadlineDevice(std::uint16_t raw, bool canRead = true, bool acceptsWrite = true)
        : rawWord(raw), readable(canRead), acceptsWordWrite(acceptsWrite) {}
};

enum class Tr5LoadlineOp { StopEc, SelectPage, WriteWord, ReadWord, StartEc };
struct Tr5LoadlineTransfer {
    Tr5LoadlineOp kind;
    std::uint8_t address, reg; // SMBus address/command or EC bank/register.
    std::uint16_t value;
    bool completed; // Fixture outcome. The original Apply slot ignores write status.
};
struct Tr5LoadlineReading {
    std::uint8_t address = 0;
    std::uint16_t rawWord = 0;
    unsigned level = 0;
    bool available = false;
};
struct Tr5LoadlineResult {
    bool supported = false, appliedNotice = false;
    int pendingAddress = -1;
    std::array<Tr5LoadlineReading, 2> readings;
    std::vector<Tr5LoadlineTransfer> transfers;
};

// Simulates only the two vrm192c load-line devices. probe6cStatus is the raw EC
// status returned by is_device_ecsmb's probe of 0x6c. No host backend is used.
class Tr5LoadlineSimulation {
public:
    Tr5LoadlineSimulation(Tr5Board board, std::uint8_t probe6cStatus,
                          const std::array<Tr5LoadlineDevice, 2> &devices);
    Tr5LoadlineResult refresh(int pendingAddress = -1);
    bool hasAddress(unsigned address) const { return address == addresses_[0] || address == addresses_[1]; }
    std::uint8_t address(std::size_t channel) const { return addresses_.at(channel); }
    // Stop at the dialog. The caller then runs the appropriate refresh on this device state.
    Tr5LoadlineResult writeEdits(const std::string &vcore0Text, const std::string &vcore1Text);
    Tr5LoadlineResult apply(const std::string &vcore0Text, const std::string &vcore1Text);
private:
    Tr5Board board_;
    std::array<std::uint8_t, 2> addresses_;
    std::array<Tr5LoadlineDevice, 2> devices_;
    void transfer(std::size_t channel, bool write, std::uint16_t value, Tr5LoadlineResult &result,
                  int pendingAddress = -1);
    void readBoth(Tr5LoadlineResult &result, int pendingAddress = -1);
};

Tr5LoadlineSimulation parseTr5LoadlineSimulation(Tr5Board board, const capture_json::Json &inputs);
BoardPanelField tr5LoadlineField(const Tr5LoadlineReading &reading, bool first);

void decodeTr5LoadlineAction(const std::string &action, const capture_json::Json &inputs,
                             BoardPanelResult &result, const std::array<std::string, 2> *edits = nullptr);
} }
