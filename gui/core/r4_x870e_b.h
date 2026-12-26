// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "amd_topology.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace octool { namespace core {
struct AmdGraniteApobDescriptorPrefix {
    std::size_t offset = 0, hobLength = 0, capturedBytes = 0;
    std::uint8_t support = 0;
    std::uint32_t declaredBytes = 0;
    std::uint64_t pointer = 0;
    bool hasSupport() const { return capturedBytes >= 25; }
    bool hasDeclaredBytes() const { return capturedBytes >= 32; }
    bool hasPointer() const { return capturedBytes >= 40; }
    const char *providerSupportGate() const;
};

struct AmdGraniteApobPair {
    int error = 0;
    std::string detail;
    bool descriptorFound = false;
    std::size_t descriptorOffset = 0;
    std::uint8_t support = 0;
    std::uint32_t declaredBytes = 0;
    std::uint64_t pointer = 0;
    std::size_t capturedBytes = 0;
    bool sameBootVerified = false;
    AmdApobTopology topology;
    // Populated only when a complete matching GUID precedes a short descriptor.
    AmdGraniteApobDescriptorPrefix descriptorPrefix;
};

// Independently supplied HOB list and full APOB container, reference BIOS 2503.
// The firmware pointer is recorded as a value; input bytes always come from the file.
AmdGraniteApobPair compareAmdGraniteApobDescriptor(const std::vector<std::uint8_t> &hobList,
                                                   const std::vector<std::uint8_t> &apobContainer,
                                                   const std::uint32_t *instance = nullptr);
std::string amdGraniteApobPairJson(const AmdGraniteApobPair &pair);
} }
