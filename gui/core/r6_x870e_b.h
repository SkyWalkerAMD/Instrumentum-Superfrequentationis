// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "r5_x870e_a.h"

namespace octool { namespace core {

struct GranitePmCommonWord {
    unsigned byteCount = 0;
    std::uint32_t rawWord = 0; // complete only at byteCount == 4
    std::string bytesHex;
};
struct GranitePmCommonWords {
    GranitePmCommonWord word288, word289, word294;
};

// The reference SMU stores the three words in the 301-word common prefix.
// Their offsets stay fixed for both target layouts and target presence masks.
GranitePmCommonWords decodeGranitePmCommonWords(const std::vector<std::uint8_t> &pm);
std::string granitePmCommonWordsJson(const GranitePmCommonWords &words);
std::string granitePmCommonWordsSummary(const GranitePmCommonWords &words);

GranitePmProducerComparison compareGranitePmCommonServices(const capture_json::Json &input,
                                                           const GranitePmCommonWords &observed);
} }
