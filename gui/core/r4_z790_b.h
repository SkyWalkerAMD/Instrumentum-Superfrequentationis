// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "intel_memory.h"

namespace octool { namespace core { namespace adl_primary {
extern const char Format[];
constexpr unsigned Version = 4;
const std::vector<IntelAdlTimingField> &fields();
void validateSequence(const IntelAdlTimingCapture &capture, unsigned pollLimit);
} } }
