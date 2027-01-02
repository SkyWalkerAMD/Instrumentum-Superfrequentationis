// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "register_update.h"

namespace octool { namespace core {
enum class IntelTurboKind { Primary, Secondary };
struct IntelTurboSnapshot {
    int error = 0;
    unsigned cpu = 0;
    IntelTurboKind kind = IntelTurboKind::Primary;
    CpuIdentity identity;
    bool valid = false, hybrid = false, programmable = false, locked = true, layoutValid = false;
    std::uint64_t platformInfo = 0, flexRatio = 0, ratios = 0, coreCounts = 0;
};
struct IntelTurboUpdate : UpdateResult {
    bool verified = false, unchanged = false;
    std::uint64_t expected = 0;
    IntelTurboSnapshot after;
};
bool hasIntelTurboProfile(const CpuIdentity &identity);
// Read-only turbo ratio/count profile: Raptor Lake-S (06_B7) and Sapphire Rapids-WS (06_8F).
// All write/apply paths strictly require hasIntelTurboProfile().
bool hasIntelTurboReadProfile(const CpuIdentity &identity);
std::uint32_t intelTurboRatioMsr(IntelTurboKind kind);
std::uint32_t intelTurboCountMsr(IntelTurboKind kind);
unsigned intelTurboByte(std::uint64_t word, unsigned group);
// Zero-count groups are unused. Active counts increase, ratios do not increase.
bool validIntelTurboLayout(std::uint64_t ratios, std::uint64_t coreCounts);
// One ratio byte only; active-core thresholds remain unchanged. The 1..85
// input policy is conservative for this client profile, not a stability claim.
int encodeIntelTurboRatio(const IntelTurboSnapshot &snapshot, unsigned group,
                          unsigned ratio, std::uint64_t &encoded);
// Change one existing, nonterminal active-core threshold. Keep the last active
// threshold and the set of active groups: the table does not prove SKU topology.
bool intelTurboThresholdEditable(const IntelTurboSnapshot &snapshot, unsigned group);
int encodeIntelTurboThreshold(const IntelTurboSnapshot &snapshot, unsigned group,
                              unsigned count, std::uint64_t &encoded);
// Raptor Lake-S B7 only. E-core table also requires CPUID's hybrid feature.
// Package tables are not per-physical-core overrides or measured frequency.
IntelTurboSnapshot readIntelTurbo(HardwareSession &session, unsigned cpu, IntelTurboKind kind);
// Read-only query variant accepting hasIntelTurboReadProfile() (06_B7 || 06_8F) on bare metal.
// Secondary (E-core) table still requires CPUID's hybrid feature; all applyIntelTurbo*()
// writers strictly require hasIntelTurboProfile() (06_B7 only).
IntelTurboSnapshot readIntelTurboReadOnly(HardwareSession &session, unsigned cpu, IntelTurboKind kind);
IntelTurboUpdate applyIntelTurboRatio(HardwareSession &session, const IntelTurboSnapshot &snapshot,
                                     unsigned group, unsigned ratio);
IntelTurboUpdate applyIntelTurboThreshold(HardwareSession &session, const IntelTurboSnapshot &snapshot,
                                         unsigned group, unsigned count);
} }
