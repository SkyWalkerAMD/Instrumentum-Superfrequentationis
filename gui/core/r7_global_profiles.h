// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <map>
#include <string>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

void decodeR7GlobalProfiles(const capture_json::Json &inputs, BoardPanelResult &result,
                            const std::map<std::string, std::string> *overrides = nullptr);
} }
