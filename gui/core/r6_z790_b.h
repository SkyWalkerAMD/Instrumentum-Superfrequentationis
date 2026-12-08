// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <array>
#include <map>
#include <string>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

const std::array<const char *, 19> &z790OcmbDomains();
void decodeR6Z790B(const capture_json::Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides = nullptr);
} }
