// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <map>
#include <string>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// Qt metacall slot 3 in the two tr5_mb2 builds. All helper replies are
// independent observations from the capture, including reads after a refusal.
void decodeR5Wrx90B(const capture_json::Json &inputs, BoardPanelResult &result,
                    const std::map<std::string, std::string> *overrides = nullptr);
} }
