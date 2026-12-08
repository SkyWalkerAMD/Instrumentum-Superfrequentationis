// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstdint>
#include <map>
#include <string>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// Pure predicate shared by the original host identity and menu consumers.
bool hostBridgeSelectsAdl(std::uint16_t vendor, std::uint16_t device);
void decodeR7GlobalHost(const capture_json::Json &inputs, BoardPanelResult &result,
                        const std::map<std::string, std::string> *overrides = nullptr);
} }
