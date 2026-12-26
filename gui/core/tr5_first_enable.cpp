// SPDX-License-Identifier: GPL-2.0-only
#include "tr5_first_enable.h"
#include "tr5_first_apply.h"
#include "bounded_json.h"
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
void Tr5EnableWriteObservation::configure(const capture_json::Json &input) {
    using namespace capture_json;
    check(input.kind == Json::Object, "Expected an Enable write capture");
    reg = static_cast<int>(uint(input.at("reg"), 255));
    check(reg == 0x58 || reg == 0x5c || reg == 0x59 || reg == 0x5d, "Unknown Enable write register");
    stage = uint(input.at("stage"), 5);
    busyReplies = uint(input.at("busy_replies"), UINT32_MAX);
    if (input.has("busy_status")) busyStatus = uint(input.at("busy_status"), 255);
    check((busyStatus & 2) != 0, "Busy Enable status requires input-buffer bit 1");
    const auto &ready = input.at("ready_status");
    if (ready.kind != Json::Null) {
        readyStatus = static_cast<int>(uint(ready, 255));
        check((readyStatus & 2) == 0, "Ready Enable status requires a clear input-buffer bit");
    }
}

namespace {
std::string portHex(unsigned value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0x" << std::hex << std::setfill('0') << std::setw(2) << value;
    return out.str();
}
}

void Tr5EnableWriteObservation::appendWire(BoardPanelResult &result) const {
    const unsigned ports[] = {0x66, 0x62, 0x62, 0x66, 0x62, 0x62};
    const unsigned bytes[] = {0x81, 0xff, 2, 0x81, static_cast<unsigned>(reg), value};
    for (unsigned i = 0; i < 6; ++i) {
        if (i == stage) {
            // legacy_quirk tr5_enable_input_buffer_wait_has_no_deadline.
            // ELF loads 10000 but never decrements it. Both originals recheck
            // 0x66 bit 1 until it clears, independently of the output-buffer bit.
            const auto phase = "EC[bank=0x02 reg=" + portHex(static_cast<unsigned>(reg)) +
                               "] gate=" + std::to_string(i) + " busy_replies=" + std::to_string(busyReplies) +
                               " busy_status=" + portHex(busyStatus);
            result.fields.emplace_back("checkBox", readyStatus < 0 ? "Pending Enable write" : "Enable write ready",
                                       phase, readyStatus < 0 ? "Waiting for input buffer" :
                                       "0x66=" + portHex(static_cast<unsigned>(readyStatus)));
            if (readyStatus < 0) return;
        }
        result.fields.emplace_back("checkBox", "Enable port output", portHex(ports[i]), portHex(bytes[i]));
    }
}

void applyTr5FirstEnable(Tr5FirstApplyBus &bus, bool checked) {
    // tr5_mb2::on_pushButton_clicked, 0x9ceef0..0x9cef4b. Both branches
    // perform all four reads. Only the old 5c and 5d values feed the writes.
    const auto old5c = bus.read(2, 0x5c);
    bus.read(2, 0x58);
    const auto old5d = bus.read(2, 0x5d);
    bus.read(2, 0x59);
    if (checked) {
        bus.write(2, 0x58, 2);
        bus.write(2, 0x5c, static_cast<std::uint8_t>(old5c & 0xfd));
    }
    bus.write(2, 0x59, 8);
    bus.write(2, 0x5d, static_cast<std::uint8_t>(checked ? old5d | 8 : old5d & 0xf7));
}
} }
