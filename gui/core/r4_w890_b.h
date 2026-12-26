// SPDX-License-Identifier: GPL-2.0-only
#pragma once

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// w890_mb constructor, from the B4 probe through the five visibility changes.
void decodeW890AddressProbe(const capture_json::Json &inputs, BoardPanelResult &result);
} }
