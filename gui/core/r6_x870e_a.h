// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "r5_x870e_a.h"

namespace octool { namespace core {
// Offline SMU context copies and two MP5 Curve Shaper rebuild stages for BIOS 2503.
GranitePmProducerComparison compareGraniteContextModel(const capture_json::Json &input);
} }
