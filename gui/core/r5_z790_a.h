// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "r4_z790_a.h"

namespace octool { namespace core { namespace adl_reset {
constexpr unsigned Version = 5;
extern const char Format[];
const std::vector<adl_mmio::Field> &fields();
void parse(const capture_json::Json &data, IntelAdlTimingCapture &capture);
void decode(IntelMemorySnapshot &snapshot);
bool stops(const IntelAdlTimingMmio &read);
// Both timing pairs buffer a mailbox value only after the original formatter
// receives a return. A busy sample alone can still populate lastReply.
bool trefsbrdBuffered(const IntelAdlTimingResult &result, bool mailbox);
const char *comparison(const IntelMemorySnapshot &snapshot);
std::string captureJson(const IntelAdlTimingCapture &capture);
std::string fieldsJson(const IntelMemorySnapshot &snapshot);
} } }
