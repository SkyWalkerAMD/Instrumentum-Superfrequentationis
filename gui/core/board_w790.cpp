// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_clock_generator.h"
#include "board_ec.h"

#include <array>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

void checkEcControlWrite(const Json &request, unsigned value) {
    check(request.kind == Json::Object && request.members.size() == 4 &&
          capture_json::equals(request.at("op"), Json::String, "write-ec") &&
          capture_json::uint(request.at("register"), 255) == 0 &&
          capture_json::uint(request.at("bank"), 255) == 4 &&
          capture_json::uint(request.at("value"), 255) == value,
          "Expected the W790 EC stop/start write at register 0, bank 4");
}

unsigned loadlineBusValue(const Json &request, const char *operation, unsigned command, unsigned max) {
    check(request.kind == Json::Object && request.members.size() == 4 &&
          capture_json::equals(request.at("op"), Json::String, operation) &&
          capture_json::uint(request.at("address"), 255) == 0xbe &&
          capture_json::uint(request.at("command"), 255) == command && request.has("value"),
          "Expected the W790 vrm152c page select or command 0x28 read");
    return capture_json::uint(request.at("value"), max);
}

void decodeLoadlineRefresh(const Json &inputs, BoardPanelResult &result) {
    const auto &transactions = inputs.at("transactions");
    check(transactions.kind == Json::Array && transactions.items.size() == 8,
          "Expected two W790 loadline reads, each with EC stop, page select, word read and EC start");
    std::array<unsigned, 2> words;
    for (std::size_t i = 0; i < words.size(); ++i) {
        const std::size_t start = i * 4;
        checkEcControlWrite(transactions.items[start], 0);
        check(loadlineBusValue(transactions.items[start + 1], "write-byte", 0, 255) == 0,
              "Both W790 vrm152c loadline readers select page zero");
        words[i] = loadlineBusValue(transactions.items[start + 2], "read-word", 0x28, 65535);
        checkEcControlWrite(transactions.items[start + 3], 2);
    }

    struct Label {
        const char *control;
        const char *name;
        std::array<unsigned, 7> thresholds;
    };
    // Each unsigned comparison is strict JA. Equality continues to the next level.
    static const Label labels[] = {
        {"label_24", "VCore LL", {{0xc88b, 0xc86b, 0xc85d, 0xc84c, 0xc83f, 0xc829, 0xc814}}},
        {"label_25", "FIVRA LL", {{0xc87f, 0xc858, 0xc849, 0xc83a, 0xc82a, 0xc81b, 0xc80c}}}
    };
    for (std::size_t i = 0; i < words.size(); ++i) {
        unsigned level = 1;
        for (unsigned bound : labels[i].thresholds) {
            if (words[i] > bound) break;
            ++level;
        }
        std::ostringstream raw;
        raw.imbue(std::locale::classic());
        raw << "0xbe[0x28]=0x" << std::hex << std::setfill('0') << std::setw(4) << words[i];
        result.fields.emplace_back(labels[i].control, labels[i].name, raw.str(), std::to_string(level));
    }
}
}

void decodeW790BoardAction(const std::string &action, const capture_json::Json &inputs,
                           BoardPanelResult &result) {
    result.panel = "w790_mb";
    if (action == "clocks-refresh") {
        decodeBoardClockGeneratorFields(inputs, result);
        return;
    }
    if (action == "loadline-refresh") {
        decodeLoadlineRefresh(inputs, result);
        return;
    }
    check(action == "rails-refresh", "Unknown W790 board action");
    // w790_mb::refresh, with one byte for each of the three original QLabels.
    const auto raw = boardEcReadBytes(inputs, {{0x22, 1}, {0x22, 2}, {0x22, 3}});
    struct Label {
        const char *control;
        const char *name;
        int base;
    };
    static const Label labels[] = {
        {"label_13", "PCH_V082", 820},
        {"label_14", "PCH_V105", 1050},
        {"label_16", "VNN Main", 1020}
    };
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const auto &label = labels[i];
        result.fields.push_back({label.control, label.name, std::to_string(raw[i]),
                                 std::to_string(boardEcDisplayValue(label.base, raw[i]))});
    }
}

} }
