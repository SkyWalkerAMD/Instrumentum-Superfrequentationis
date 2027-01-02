// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "r8_hw_transport.h"
#include "register_update.h"
#include <cstdint>
#include <vector>

namespace octool { namespace core {
struct UmcField {
    unsigned id, group;
    const char *name;
    std::uint32_t offset;
    unsigned low, high;
};
struct UmcRegister {
    std::uint32_t offset = 0, value = 0;
};
struct UmcValue {
    unsigned id = 0;
    std::uint32_t offset = 0, raw = 0, encoded = 0;
    int error = 0;
    bool unmapped = false;
};
struct UmcDecode {
    int error = 0;
    std::vector<UmcValue> values;
};
struct UmcTarget {
    unsigned cpu = 0, bus = 0, device = 0, function = 0;
    // Address index, NOT a DIMM label or a physical channel number. No search.
    unsigned bank = 0;
    // Explicit refresh register selection: four blocks, four words per block.
    unsigned refreshSlot = 0;
};
struct UmcSnapshot {
    int error = 0;
    UmcTarget target;
    CpuIdentity identity;
    std::uint32_t pciIdentity = 0;
    std::vector<UmcRegister> registers;
    UmcDecode decoded;
};
struct AmdUmcBankTimings {
    unsigned bank = 0;
    unsigned refreshSlot = 0;
    bool refreshSlotAutoDetected = false;
    std::uint32_t mclkMhz = 0;
    std::uint32_t mtS = 0;
    std::uint32_t tcl = 0;
    std::uint32_t trcdrd = 0;
    std::uint32_t trcdwr = 0;
    std::uint32_t trp = 0;
    std::uint32_t tras = 0;
    std::uint32_t trc = 0;
    std::uint32_t tfaw = 0;
    std::uint32_t trfc = 0;
    std::uint32_t trfc2 = 0;
    std::uint32_t trfcsb = 0;
    std::uint32_t trefi = 0;
    std::uint32_t twr = 0;
    std::uint32_t trtp = 0;
    std::uint32_t trrdL = 0;
    std::uint32_t trrdS = 0;
    std::uint32_t twtrL = 0;
    std::uint32_t twtrS = 0;
    std::uint32_t tcwl = 0;
    bool gearDownEn = false;
    bool cmd2t = false;
    bool trfcValid = false;
    unsigned unmappedRegistersSkipped = 0;
};
struct AmdUmcMemtimeOptions {
    unsigned pciBus = 0;
    unsigned pciDevice = 0;
    unsigned pciFunction = 0;
    bool explicitBank = false;
    unsigned bank = 0;
    unsigned maxScanBanks = 12;
    bool explicitRefreshSlot = false;
    unsigned refreshSlot = 0;
    std::uint32_t smnDelayUs = 4000u;
};
struct AmdUmcMemtimeSnapshot {
    int error = 0;
    std::uint32_t pciIdentity = 0;
    std::vector<AmdUmcBankTimings> banks;
    unsigned primaryBank = 0;
    unsigned refreshSlot = 0;
    bool refreshSlotAutoDetected = false;
    std::uint32_t mclkMhz = 0;
    std::uint32_t mtS = 0;
    std::uint32_t tcl = 0;
    std::uint32_t trcdrd = 0;
    std::uint32_t trcdwr = 0;
    std::uint32_t trp = 0;
    std::uint32_t tras = 0;
    std::uint32_t trc = 0;
    std::uint32_t tfaw = 0;
    std::uint32_t trfc = 0;
    std::uint32_t trfc2 = 0;
    std::uint32_t trfcsb = 0;
    std::uint32_t trefi = 0;
    std::uint32_t twr = 0;
    std::uint32_t trtp = 0;
    std::uint32_t trrdL = 0;
    std::uint32_t trrdS = 0;
    std::uint32_t twtrL = 0;
    std::uint32_t twtrS = 0;
    std::uint32_t tcwl = 0;
    bool gearDownEn = false;
    bool cmd2t = false;
    bool trfcValid = false;
    unsigned unmappedRegistersSkipped = 0;
};
bool isUmcRegisterUnmapped(std::uint32_t raw);
const std::vector<UmcField> &amdUmcFields();
const char *amdUmcGroupName(unsigned group);
std::vector<std::uint32_t> amdUmcOffsets(unsigned refreshSlot);
// Original field encodings, without invented cycles/MHz or DDR-generation
// interpretation. Missing registers stay missing; duplicates invalidate input.
// Offline decode preserves pinned raw-vector outputs and flags 0xFFFFFFFF via
// UmcValue::unmapped.
UmcDecode decodeAmdUmc(const std::vector<UmcRegister> &registers, unsigned refreshSlot);
// Explicit read of one selected bank. CPUID Family 1Ah plus PCI 1022:153a or
// 1022:14d8, matching original Shimada/Granite routing. This does not certify
// a board/firmware. E0 index writes are required, but E4 is NEVER written.
// Live unmapped 0xFFFFFFFF registers (e.g. Granite Ridge 0x11ac..0x121c) are
// preserved in registers[] and marked -ENODATA/unmapped in decoded.values[].
// No constructor-time access, PCI enumeration, channel search or retries.
UmcSnapshot readAmdUmc(HardwareSession &session, const UmcTarget &target);
// ELF-verified (AMD_UMC 0x26a75b..0x26ab31) live AMD UMC auto-scan & DDR5
// timing decode over PCI indirect SMN 0xe0/0xe4. Verifies AMD PCI vendor
// (0x1022) before any SMN access, scans active UMC banks (MemClkFreq in
// 1..65000), auto-detects the active refresh slot ((val & 0xfff) != 0x138),
// and skips 0xFFFFFFFF unmapped registers cleanly. E4 is NEVER written.
AmdUmcMemtimeSnapshot readAmdUmcMemtime(R8LowLevelBus &bus,
                                        const AmdUmcMemtimeOptions &opts = AmdUmcMemtimeOptions());
} }
