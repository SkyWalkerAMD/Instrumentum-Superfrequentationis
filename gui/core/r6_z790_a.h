// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "r4_z790_a.h"

namespace octool { namespace core { namespace adl_refresh {
constexpr unsigned Version = 6;
extern const char Format[];
const std::vector<adl_mmio::Field> &fields();
void parseContext(const capture_json::Json &data, IntelAdlTimingCapture &capture);
std::string contextJson(const IntelAdlTimingCapture &capture);
} } }
