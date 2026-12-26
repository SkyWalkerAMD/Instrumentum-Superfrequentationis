// SPDX-License-Identifier: GPL-2.0-only
#pragma once

namespace octool { namespace core {
namespace capture_json { struct Json; }
struct BoardPanelResult;

// Optional MBEC-X690-0139 firmware observation for WRX90E BIOS 1405.
void decodeWrx90TmcFirmware1405(const capture_json::Json &inputs, BoardPanelResult &result);
} }
