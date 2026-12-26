// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "amd_granite_core_status.h"
#include "r4_x870e_b.h"
#include <string>

namespace octool { namespace core {

struct GraniteHobLookups {
    int error = 0;
    const char *detail = "";
    std::size_t capturedBytes = 0, endOffset = 0, coreOffset = 0;
    std::vector<std::size_t> coreGuidOffsets, descriptorGuidOffsets;
    AmdGraniteCoreStatus coreStatus;
    AmdGraniteApobDescriptorPrefix descriptor;
};

// ProArt X870E 2503. Inspect the first core-status and APOB descriptor GUIDs in
// one complete PI HOB list. A missing GUID or disabled provider is an observed
// outcome. A malformed file publishes neither selection. Offsets are file-relative.
GraniteHobLookups inspectGraniteHobLookups(const std::vector<std::uint8_t> &list);
std::string graniteHobLookupsJson(const GraniteHobLookups &lookups);
std::string graniteHobLookupsSummary(const GraniteHobLookups &lookups);

} }
