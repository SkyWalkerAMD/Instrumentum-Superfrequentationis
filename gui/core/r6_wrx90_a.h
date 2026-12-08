// SPDX-License-Identifier: GPL-2.0-only
#pragma once

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// Independent MBEC-X690-0139 startup or peripheral observation on a WRX90E capture.
void decodeWrx90TmcPeripherals1405(const capture_json::Json &inputs, BoardPanelResult &result);
} }
