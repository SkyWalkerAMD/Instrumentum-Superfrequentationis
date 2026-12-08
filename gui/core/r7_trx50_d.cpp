// SPDX-License-Identifier: GPL-2.0-only
#include "r7_trx50_d.h"
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_wrx90_c.h"

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

Tr5Mb2Readings cachedReadings(const Json &snapshot) {
    const auto &readings = snapshot.at("readings");
    Tr5Mb2Readings values;
    check(readings.kind == Json::Object && readings.members.size() == values.size(),
          "Expected the fourteen named TR5 readouts");
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto &number = readings.at(tr5Mb2Row(i).label);
        check(number.kind == Json::Number && !number.text.empty(), "Expected a signed TR5 readout");
        if (number.text.front() == '-') {
            Json magnitude = number;
            magnitude.text.erase(0, 1);
            const auto value = capture_json::uint(magnitude, 2147483648u);
            values[i] = static_cast<std::int32_t>(-static_cast<std::int64_t>(value));
        } else {
            values[i] = static_cast<std::int32_t>(capture_json::uint(number, 2147483647u));
        }
    }
    return values;
}

std::uint8_t enableByte(const Json &snapshot) {
    return static_cast<std::uint8_t>(capture_json::uint(snapshot.at("enable"), 255));
}
}

void decodeR7Trx50D(const Json &inputs, BoardPanelResult &result,
                    const std::map<std::string, std::string> *overrides) {
    check(result.action == "mb2-named-publication" && !overrides,
          "Expected a read-only named TR5 publication capture");
    check(capture_json::equals(inputs.at("original_os"), Json::String, "windows"),
          "The named TR5 post-clock cache requires the Windows edition");
    const auto events = capture_json::uint(inputs.at("completed_events"), 16);
    const bool hasEnable = inputs.has("enable");
    const bool hasPrevious = inputs.has("previous");
    const auto current = cachedReadings(inputs);
    check(inputs.members.size() == 3u + (hasEnable ? 1u : 0u) + (hasPrevious ? 1u : 0u),
          "Unknown named TR5 publication member");
    check(hasEnable || events < 15, "Missing return byte for the completed Enable read");
    const std::uint8_t enable = hasEnable ? enableByte(inputs) : std::uint8_t(0);

    auto view = tr5Mb2InitialView();
    if (hasPrevious) {
        const auto &prior = inputs.at("previous");
        check(prior.kind == Json::Object && prior.members.size() == 2,
              "Expected the preceding completed TR5 publication");
        publishTr5Mb2Readings(cachedReadings(prior), enableByte(prior), 16, view);
    }
    result.panel = "tr5_mb2";
    publishTr5Mb2Readings(current, enable, events, view, &result);
    // The PE clears the constructor gate immediately after the checkbox setter returns.
    result.fields.emplace_back("first_refresh", "First-refresh gate", hasPrevious ? "false" : "true",
                               !hasPrevious && events < 16 ? "true" : "false");
    result.detail = events == 16 ? "All fourteen readouts and Enable were published." :
        "Named TR5 publication paused after " + std::to_string(events) + " of 16 callbacks.";
}
} }
