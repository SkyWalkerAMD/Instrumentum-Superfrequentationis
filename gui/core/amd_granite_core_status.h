// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace octool { namespace core {
// Firmware-target/local-core coordinates from one exact GUID HOB layout.
// Neither the target ordinal nor these masks identify PM slots, APIC IDs or
// OS CPUs. The two opaque flags do not establish SMT or physical identities.
// Absent targets use ff/0/zero-state sentinel rows, not measured fuse states.
struct AmdGraniteCoreStatusTarget {
    unsigned index = 0;
    bool present = false;
    std::uint32_t disabledMask = 0, enabledMask = 0, overlapMask = 0;
    std::array<unsigned, 8> states{};
    unsigned consumerNonzeroStates = 0;
};
struct AmdGraniteCoreStatus {
    int error = 0;
    bool valid = false;
    std::uint32_t presenceMask = 0, fuseFlag = 0, inverseControlFlag = 0;
    std::array<AmdGraniteCoreStatusTarget, 2> targets{};
    unsigned consumerNonzeroStates = 0;
};
// Strict 528-byte HOB, including type/length/reserved/GUID. The 500-byte payload
// follows the 24-byte GUID header; ignore the final four allocator padding
// bytes, whose contents are unspecified. All unused target fields in the
// payload must be zero. Retain overlapping disabled/enabled bits; disabled has
// priority in the stored state. A malformed record publishes no partial data.
AmdGraniteCoreStatus decodeAmdGraniteCoreStatus(const std::vector<std::uint8_t> &bytes);
constexpr std::size_t GraniteHobListMaxBytes = 1024 * 1024;
struct AmdGraniteCoreStatusLookup {
    int error = 0;
    const char *detail = "";
    std::size_t recordOffset = 0;
    AmdGraniteCoreStatus status;
};
// A list begins at its first generic HOB header. Select the first matching
// GUID, as in the PEI consumer. Later duplicate records are never consulted.
AmdGraniteCoreStatusLookup locateAmdGraniteCoreStatus(const std::vector<std::uint8_t> &bytes);
const char *amdGraniteCoreStateName(unsigned state);
// Literal cell token printed by the reference PEI consumer. It skips absent targets.
const char *amdGraniteCoreDisplayToken(bool present, unsigned state);
constexpr unsigned GraniteHobPmRowCount = 18;
constexpr std::size_t GraniteHobPmMaxBytes = 2452;
struct AmdGraniteHobPmCell {
    int pmSlot = -1;
    unsigned byteOffset = 0;
    std::uint32_t raw = 0;
};
struct AmdGraniteHobPmRow {
    int error = 0;
    const char *detail = "";
    unsigned row = 0;
    std::array<std::array<AmdGraniteHobPmCell, 8>, 2> targets{};
};
// Select a raw PM word at each HOB-derived reference storage coordinate.
// A negative pmSlot marks an absent HOB target. Even a nonfinite bit pattern
// is an observed word. The two files provide no same-boot or physical binding.
AmdGraniteHobPmRow compareAmdGraniteHobPmRow(const AmdGraniteCoreStatus &status,
                                             const std::vector<std::uint8_t> &pm,
                                             std::uint32_t version, unsigned row);
} }
