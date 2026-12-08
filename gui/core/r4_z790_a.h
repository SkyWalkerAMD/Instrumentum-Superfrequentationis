// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "bounded_json.h"
#include "intel_memory.h"

namespace octool { namespace core { namespace adl_mmio {
struct Field {
    const char *name;
    std::uint32_t offset;
    unsigned low, high;
};

extern const char GroupFormat[];
constexpr unsigned GroupVersion = 3;
const std::vector<Field> &fields(unsigned version = GroupVersion);
std::string hex(std::uint64_t value, unsigned width);
std::uint64_t word64(const capture_json::Json &item);
IntelAdlTimingMmio parseObservation(const capture_json::Json &item);
IntelAdlTimingMmio parseRowObservation(const capture_json::Json &item, bool named);
std::string observationJson(const IntelAdlTimingMmio &observation, const char *field = nullptr);
void decodeAccessor(const IntelAdlTimingMmio &read, unsigned low, unsigned high,
                    IntelMemoryValue &value, IntelAdlTimingResult &result);
void parseGroup(const capture_json::Json &data, IntelAdlTimingCapture &capture);
void decodeGroup(IntelMemorySnapshot &snapshot);
std::string groupJson(const IntelMemorySnapshot &snapshot);
const char *rowStatus(const IntelMemorySnapshot &snapshot, unsigned row);
} } }
