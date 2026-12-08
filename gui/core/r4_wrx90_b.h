// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "bounded_json.h"

namespace octool { namespace core {
struct BoardPanelResult;

// The widget texts are available even when a probe has not reached the
// clock-generator registers. Both the constructor and the later reads use them.
inline std::map<std::string, std::string> parseTr5ClockPriorDisplay(const capture_json::Json &config) {
    using namespace capture_json;
    check(config.kind == Json::Object, "Expected a clock generator object");
    std::map<std::string, std::string> texts;
    if (config.has("prior_display")) {
        const auto &prior = config.at("prior_display");
        check(prior.kind == Json::Object, "Expected initial clock edit texts");
        for (const auto &entry : prior.members) {
            check((entry.first == "d1_5" || entry.first == "d1_6") && entry.second.kind == Json::String,
                  "Expected a text for an original clock edit");
            texts.emplace(entry.first, entry.second.text);
        }
    }
    return texts;
}

// The caller has matched the shared tr5_mb2 panel by PCI vendor and DMI.
// constructor-probes ends at the refresh call. clocks-init-refresh follows
// that call through the two clock edits, using the page retained by the probe.
void decodeTr5ConstructorProbes(const capture_json::Json &inputs, BoardPanelResult &result);
} }
