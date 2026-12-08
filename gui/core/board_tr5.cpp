// SPDX-License-Identifier: GPL-2.0-only
#include "board_tr5.h"
#include "board_panel.h"
#include "bounded_json.h"
#include "tr5_first_apply.h"
#include "tr5_full_refresh.h"
#include "tr5_loadline.h"
#include <cerrno>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
Tr5Board matchTr5Board(std::uint16_t pciVendor, const std::string &dmi) {
    if (pciVendor != 0x1022 && pciVendor != 0x1002) return Tr5Board::Unsupported;
    if (dmi.find("WRX90E") != std::string::npos) return Tr5Board::Wrx90e;
    if (dmi.find("TRX50") != std::string::npos) return Tr5Board::Trx50;
    return Tr5Board::Unsupported;
}

Tr5ClockResult refreshTr5Clocks(std::uint16_t pciVendor, const std::string &dmi,
                                const Tr5ClockFixture &fixture, bool respondsAtD2) {
    Tr5ClockResult result;
    result.board = matchTr5Board(pciVendor, dmi);
    if (result.board == Tr5Board::Unsupported) {
        result.error = -ENODEV;
        return result;
    }
    static_cast<ClockGeneratorResult &>(result) = refreshClockGenerator(fixture, respondsAtD2);
    return result;
}

Tr5Selector0Reading decodeTr5Selector0(const std::array<std::uint8_t,5> &replies) {
    Tr5Selector0Reading result;
    result.rawVcore = static_cast<std::uint16_t>((replies[0] << 8) | replies[1]);
    result.mode = replies[2];
    result.rawOffset = static_cast<std::uint16_t>((replies[3] << 8) | replies[4]);
    if (result.rawVcore && result.mode != 2 && result.mode != 3)
        result.vcoreDisplay = 5u * result.rawVcore + 245;
    result.offsetDisplay = 5u * result.rawOffset;
    return result;
}

Tr5Vcore0Result refreshTr5Vcore0(std::uint16_t pciVendor, const std::string &dmi,
                                const std::vector<std::uint8_t> &replies) {
    Tr5Vcore0Result result;
    result.board = matchTr5Board(pciVendor, dmi);
    if (result.board == Tr5Board::Unsupported) {
        result.error = -ENODEV;
        return result;
    }
    if (replies.size() != 5) {
        result.error = -EINVAL;
        return result;
    }
    const std::uint8_t regs[] = {7, 8, 5, 9, 10};
    result.accesses.push_back({true, 2, 4, 0});
    for (unsigned i = 0; i < 5; ++i)
        result.accesses.push_back({false, regs[i], 4, replies[i]});
    static_cast<Tr5Selector0Reading &>(result) = decodeTr5Selector0(
        {{replies[0], replies[1], replies[2], replies[3], replies[4]}});
    return result;
}

void decodeTr5BoardAction(const std::string &action, const capture_json::Json &inputs,
                          BoardPanelResult &result) {
    result.panel = "tr5_mb2";
    if (action == "full-refresh") {
        decodeTr5FullRefresh(inputs, result);
        return;
    }
    if (action == "first-apply") {
        decodeTr5FirstApply(inputs, result);
        return;
    }
    if (action == "clocks-refresh") {
        bool respondsAtD2 = true;
        if (inputs.has("responds_at_d2")) {
            const auto &probe = inputs.at("responds_at_d2");
            capture_json::check(probe.kind == capture_json::Json::Boolean, "Expected boolean responds_at_d2");
            respondsAtD2 = probe.text == "true";
        }
        decodeBoardClockGeneratorFields(inputs, result, respondsAtD2);
        return;
    }
    if (action == "vcore0-refresh") {
        const auto &input = inputs.at("ec_selector0");
        capture_json::check(input.kind == capture_json::Json::Array && input.items.size() == 5,
                            "EC selector 0 requires five mock read bytes (7, 8, 5, 9, 10)");
        std::vector<std::uint8_t> replies;
        for (const auto &byte : input.items)
            replies.push_back(static_cast<std::uint8_t>(capture_json::uint(byte, 255)));
        const auto reading = refreshTr5Vcore0(result.pciVendor, result.dmiProduct, replies);
        if (reading.error) {
            result.error = reading.error;
            return;
        }
        std::ostringstream vcore, offset;
        vcore.imbue(std::locale::classic());
        offset.imbue(std::locale::classic());
        vcore << "R7:R8=0x" << std::hex << std::setfill('0') << std::setw(4) << reading.rawVcore
              << " R5=0x" << std::setw(2) << unsigned(reading.mode);
        offset << "R9:R10=0x" << std::hex << std::setfill('0') << std::setw(4) << reading.rawOffset;
        result.fields.emplace_back("label_8", "Vcore0", vcore.str(), std::to_string(reading.vcoreDisplay));
        result.fields.emplace_back("label_40", "Core0 Offset", offset.str(), std::to_string(reading.offsetDisplay));
        return;
    }
    if (action == "enable-refresh") {
        const auto byte = capture_json::uint(inputs.at("ec_5d_02"), 255);
        std::ostringstream raw;
        raw.imbue(std::locale::classic());
        raw << "EC[bank=0x02 reg=0x5d]=0x" << std::hex << std::setw(2) << std::setfill('0') << byte;
        result.fields.emplace_back("checkBox", "Enable", raw.str(), (byte & 8) ? "true" : "false");
        return;
    }
    decodeTr5LoadlineAction(action, inputs, result);
}
} }
