// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <map>
#include <string>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// Fixed ProArt X870E 2503 SMU/MP5 source captures. All observations are file inputs.
void decodeR7X870eA(const capture_json::Json &inputs, BoardPanelResult &result,
                    const std::map<std::string, std::string> *overrides = nullptr);
} }
