// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "register_update.h"
#include <array>
#include <string>
#include <vector>

namespace octool { namespace core {
struct IntelMemoryTarget { unsigned cpu = 0, controller = 0, channel = 0; };
struct IntelMemoryRegister {
    std::uint32_t offset = 0;
    std::uint64_t raw = 0;
};
struct IntelMemoryRegisterSpec { std::uint32_t offset; int width; };
struct IntelMemoryField {
    const char *name;
    std::uint32_t offset;
    unsigned low, high;
    // Bit 0: DDR4, bit 1: DDR5.
    unsigned dramTypes;
    const char *unit;
    // Zero for channel-wide fields, otherwise the required occupied-rank bit.
    unsigned rankBit;
    bool zeroAllowed;
    IntelMemoryField(const char *n, std::uint32_t o, unsigned l, unsigned h,
                     unsigned types, const char *u = "tCK", unsigned rank = 0, bool zero = false)
        : name(n), offset(o), low(l), high(h), dramTypes(types), unit(u), rankBit(rank), zeroAllowed(zero) {}
};
struct IntelMemoryValue {
    unsigned encoded = 0;
    int error = 0;
};
struct IntelAdlTimingTransaction {
    std::uint64_t request = 0;
    std::vector<std::uint64_t> reads;
    bool readError = false;
    std::string field;
};
struct IntelAdlTimingMmio {
    enum State { Missing, Read, MappingFailed, ReadError, KmodResult, MappingUnobserved, MappedWordMissing } state = Missing;
    std::uint32_t offset = 0, raw = 0;
    enum RequestStatus { NotRecorded, Ok, Error } requestStatus = NotRecorded;
    std::vector<std::uint64_t> completionReads;
    std::uint64_t returnedWord = 0;
    bool hasReturnedWord = false;
    std::size_t kmodSamplesConsumed() const;
    bool kmodCompleted() const;
};
struct IntelAdlTimingCapture {
    // Original list order: MC0 CH0, MC0 CH1, MC1 CH0, MC1 CH1.
    std::array<std::uint64_t, 4> rtl{};
    unsigned selectedRow = 0;
    bool hasSelection = true;
    std::vector<IntelAdlTimingTransaction> transactions;
    unsigned version = 1;
    IntelAdlTimingMmio tppdMmio;
    // Contiguous observations from the selected MMIO timing group.
    std::vector<IntelAdlTimingMmio> mmioRows;
    bool mmioCaptureTimedOut = false, mmioSetTextObserved = false;
    IntelAdlTimingMmio followingMmio;
    bool hasTrefsbrdSources = false;
    IntelAdlTimingMmio trefsbrdMmio;
    std::array<std::uint64_t, 4> trefsbrdMailboxRtl{};
    bool hasTrefiSources = false;
    IntelAdlTimingMmio trefiMmio;
    std::array<std::uint64_t, 4> trefiMailboxRtl{};
    int madD800Type = -1;
};
struct IntelAdlTimingField {
    const char *name;
    unsigned index, low, high, displayBias;
};
struct IntelAdlTimingResult {
    std::uint64_t lastReply = 0;
    bool hasReply = false, originalDisplayReached = false;
};
const std::array<IntelAdlTimingField, 2> &intelAdlTimingFields();
const std::vector<IntelAdlTimingField> &intelAdlTimingFields(unsigned version);
struct IntelMemorySnapshot {
    int error = 0;
    bool valid = false, offline = true;
    unsigned version = 6;
    IntelMemoryTarget target;
    CpuIdentity identity;
    std::uint32_t pciIdentity = 0;
    std::uint64_t mchbar = 0;
    unsigned dramType = 0, rankMask = 0, commandStretch = 0, nTo1 = 0;
    bool gear2 = false, gear4 = false, noGear2Divide = false, noGear4Divide = false;
    std::vector<IntelMemoryRegister> registers;
    std::vector<IntelMemoryValue> values;
    std::string detail;
    bool adlMailbox = false, adlMmioGroup = false;
    IntelAdlTimingCapture adl;
    unsigned adlPresenceMask = 0, adlTargetId = 0;
    std::array<IntelAdlTimingResult, 26> adlResults{};
    std::uint32_t adlTppdOffset = 0;
    bool adlTppdPreviousRowIncomplete = false;
};
// Compares captured display numbers and their read status across the two windows.
const char *intelAdlTppdComparison(const IntelMemorySnapshot &snapshot);
void decodeIntelAdlTimingReply(const IntelAdlTimingTransaction &transaction, const IntelAdlTimingField &field,
                               IntelMemoryValue &value, IntelAdlTimingResult &result);
// V1: 12 registers / 30 fields. V2: 14 / 43 adds RTL and power-down.
// V3: 18 / 57 adds refresh policy, self-refresh and ZQ calibration.
// V4: 19 / 68 adds DDRIO low-power timing and indication configuration.
// V5: 21 / 79 adds stored ODT pin masks and write-data delay configuration.
// V6: 22 / 83 adds stored DDR4 MPR temperature classes per occupied rank.
// An unknown version has no register or field definitions.
const std::vector<IntelMemoryRegisterSpec> &intelMemoryRegisters(unsigned version = 6);
const std::vector<IntelMemoryField> &intelMemoryFields(unsigned version = 6);
const char *intelMemoryUnit(const IntelMemorySnapshot &snapshot, const IntelMemoryField &field);
struct IntelMemoryTemperatureClass {
    const char *name, *label;
    unsigned requiredRefreshMultiplier;
};
// Describes a stored category, never a fresh sensor sample or active refresh rate.
// Unsupported DRAM, absent ranks and reserved codes have no interpretation.
const IntelMemoryTemperatureClass *intelMemoryTemperature(const IntelMemoryField &field, const IntelMemoryValue &value);
// MC0/channel0-relative offsets. Shared D800 has no channel offset; D80C uses
// +4 for channel 1, while channel timing/configuration registers use +0x800.
std::uint32_t intelMemoryOffset(const IntelMemoryTarget &target, std::uint32_t offset);
IntelMemorySnapshot decodeIntelMemory(const IntelMemoryTarget &target, const std::vector<IntelMemoryRegister> &registers, unsigned version = 6);
// Explicit one-channel read, never a write. CPUID 06_B7 and PCI 8086:A700 at
// 0000:00:00.0 only. Two complete matching reads do not promise atomicity.
IntelMemorySnapshot readIntelMemory(HardwareSession &session, const IntelMemoryTarget &target);
// Exact hex strings preserve 64-bit register words through GUI/CLI JSON.
std::string intelMemoryJson(const IntelMemorySnapshot &snapshot);
IntelMemorySnapshot parseIntelMemoryCapture(const std::string &json);
} }
