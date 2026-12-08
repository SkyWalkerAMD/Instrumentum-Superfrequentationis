// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <cstddef>
#include <map>
#include <string>

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;
// Shared by the Apply button and the independent read-only window capture.
std::string refreshW890RailWindow(const capture_json::Json &inputs, unsigned vcoreMode,
                                  BoardPanelResult &result, unsigned &gate, std::size_t &published,
                                  const std::map<std::string, std::string> &edits = {});
void decodeR6W890B(const capture_json::Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides = nullptr);
} }
