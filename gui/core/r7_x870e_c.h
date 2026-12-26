// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "r5_x870e_a.h"
#include <array>

namespace octool { namespace core {
struct AmdPmField;

enum class GranitePmCoreRateAction { Updated, GatedZero, RetainedCarry };

struct GranitePmCoreRateState {
    std::uint32_t timer = 0, pendingTicks = 0, word10 = 0, word12 = 0;
    std::uint32_t row4Bits = 0, row12Bits = 0;
    bool elapsedCarry = false;
};
struct GranitePmCoreRateSample {
    GranitePmCoreRateState after;
    GranitePmCoreRateAction action = GranitePmCoreRateAction::Updated;
    std::uint32_t intervalTicks = 0, rateTicks = 0;
    bool statusGated = false, emptyResponse = false;
};
struct GranitePmTargetRateSample {
    std::uint32_t timer = 0, acceptedCounter = 0, intervalTicks = 0, row6Bits = 0;
};
struct GranitePmRateSample {
    std::array<GranitePmCoreRateSample, 8> cores;
    GranitePmTargetRateSample target;
};
struct GranitePmRateWord {
    unsigned offset = 0;
    std::uint32_t simulated = 0, captured = 0;
};
struct GranitePmCounterRatesComparison : GranitePmProducerComparison {
    unsigned target = 0, width = 0, compactOrdinal = 0;
    std::vector<GranitePmRateSample> samples;
    std::array<GranitePmRateWord, 8> coreRow4, coreRow12;
    GranitePmRateWord targetRow6;
};

// One complete Granite PM file and a separate sequence of fixed-size responses
// for one present firmware target. Each target has eight local storage slots.
GranitePmCounterRatesComparison compareGranitePmCounterRates(const capture_json::Json &input,
    std::uint32_t version, const std::vector<std::uint8_t> &pm);
// Empty for fields outside this comparison. Suitable for the PM table's status column.
std::string granitePmCounterRateStatus(const GranitePmCounterRatesComparison &comparison,
                                       const AmdPmField &field);
} }
