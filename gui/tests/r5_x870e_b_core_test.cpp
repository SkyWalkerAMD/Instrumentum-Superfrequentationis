// SPDX-License-Identifier: GPL-2.0-only
#include "amd_pbo.h"
#include "amd_apob_fixture.h"
#include "bounded_json.h"
#include "r4_x870e_b.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <iostream>

using namespace octool::core;

namespace {
using Bytes = std::vector<std::uint8_t>;

void putWord(Bytes &table, unsigned cell, std::uint32_t word) {
    for (unsigned i = 0; i < 4; ++i)
        table[4 * cell + i] = static_cast<std::uint8_t>(word >> (8 * i));
}

void putCount(Bytes &table, unsigned cell, int value) {
    const float count = static_cast<float>(value);
    std::uint32_t word = 0;
    static_assert(sizeof(count) == sizeof(word), "MP5 uses binary32");
    std::memcpy(&word, &count, sizeof(word));
    putWord(table, cell, word);
}

void checkAllMasks(const AmdCurveShaperPreview &preview) {
    for (unsigned pattern = 0; pattern < (1u << 15); ++pattern) {
        Bytes table(GraniteShaperMp5TableBytes, 0);
        unsigned matches = 0;
        for (unsigned cell = 0; cell < 15; ++cell) {
            const unsigned point = cell / 5;
            const unsigned tier = cell % 5;
            const bool same = (pattern & (1u << (3 * tier + point))) != 0;
            putCount(table, cell, preview.tiers[tier][point].forwarded + (same ? 0 : 1));
            if (same) ++matches;
        }
        const auto result = compareAmdCurveShaper(preview, table);
        assert(!result.error && result.matchingPoints == matches);
        unsigned prefix = 0;
        for (unsigned bits = pattern; (bits & 7u) == 7u; bits >>= 3) ++prefix;
        assert(result.maxCompletedPrefix == prefix);
        for (unsigned tier = 0; tier < 5; ++tier)
            assert(result.tierMatchMasks[tier] == ((pattern >> (3 * tier)) & 7u));
    }
}

void checkEmpty(const AmdCurveShaperComparison &result, int error) {
    assert(result.error == error && result.matchingPoints == 0 && result.maxCompletedPrefix == 0);
    for (unsigned mask : result.tierMatchMasks) assert(mask == 0);
}

unsigned checkRejected(const AmdCurveShaperPreview &preview, const Bytes &full) {
    unsigned cases = 0;
    for (std::size_t length = 0; length <= full.size() + 1; ++length) {
        if (length == full.size()) continue;
        auto table = full;
        table.resize(length);
        checkEmpty(compareAmdCurveShaper(preview, table), -EINVAL);
        ++cases;
    }
    // A bad final cell must discard all tiers already decoded.
    for (unsigned cell = 0; cell < 15; ++cell) {
        for (const auto bits : {0x80000000u, 0x7f800000u, 0x7fc00000u,
                                0x3f000000u, 0x43000000u, 0xc3010000u}) {
            auto table = full;
            putWord(table, cell, bits);
            checkEmpty(compareAmdCurveShaper(preview, table), -EINVAL);
            ++cases;
        }
    }
    auto rejected = preview;
    rejected.error = -EIO;
    checkEmpty(compareAmdCurveShaper(rejected, full), -EIO);
    return cases + 1;
}

Bytes descriptor(unsigned length, unsigned support) {
    const std::uint8_t guid[] = {0xf3,0x74,0xb1,0x30,0x12,0x77,0xca,0x4c,
                                 0xbd,0x13,0xd0,0xb8,0xa8,0x80,0x19,0x97};
    Bytes hob(48, 0);
    amd_apob_fixture::word(hob, 0, 4u | (length << 16));
    std::copy(guid, guid + 16, hob.begin() + 8);
    hob[24] = static_cast<std::uint8_t>(support);
    amd_apob_fixture::word(hob, 28, UINT32_MAX);
    amd_apob_fixture::word(hob, 32, 0xe62a3145u);
    amd_apob_fixture::word(hob, 36, 0xf1972843u);
    hob.resize(length);
    return hob;
}

void checkDescriptor(const Bytes &list, const Bytes &apob, unsigned offset, unsigned declared,
                     unsigned captured, unsigned support) {
    const auto pair = compareAmdGraniteApobDescriptor(list, apob);
    const auto parsed = capture_json::Parser(amdGraniteApobPairJson(pair), 4096).parse();
    const bool complete = declared >= 40 && captured == declared;
    const bool prefix = captured >= 24 && !complete;
    assert(!pair.sameBootVerified && parsed.at("pointer_dereferenced").text == "false");
    assert(parsed.at("same_boot_verified").text == "false" && pair.descriptorFound == complete);
    assert(pair.error == (complete ? (support ? 0 : -ENOENT) : -EINVAL));
    assert(parsed.has("descriptor_prefix") == prefix && parsed.has("descriptor_offset") == complete);
    if (!prefix) return;
    const auto &p = parsed.at("descriptor_prefix");
    assert(p.at("guid").text == "30b174f3-7712-4cca-bd13-d0b8a8801997");
    assert(p.at("offset").text == std::to_string(offset) && p.at("hob_length").text == std::to_string(declared));
    assert(p.at("captured_bytes").text == std::to_string(captured));
    assert((p.at("support_byte").kind == capture_json::Json::Number) == (captured >= 25));
    assert((p.at("declared_bytes").kind == capture_json::Json::Number) == (captured >= 32));
    assert((p.at("pointer").kind == capture_json::Json::String) == (captured >= 40));
    if (captured >= 25) assert(p.at("support_byte").text == std::to_string(support));
    else assert(p.at("support_byte").kind == capture_json::Json::Null);
    if (captured >= 32) assert(p.at("declared_bytes").text == "4294967295");
    else assert(p.at("declared_bytes").kind == capture_json::Json::Null);
    if (captured >= 40) assert(p.at("pointer").text == "0xf1972843e62a3145");
    else assert(p.at("pointer").kind == capture_json::Json::Null);
    const char *gate = captured < 25 ? "not_observed" : !support ? "disabled" :
                       captured < 40 ? "pointer_missing" : "pointer_available";
    assert(p.at("provider_support_gate").text == gate && !parsed.has("pointer") && !parsed.has("size_matches"));
}

unsigned checkHobPrefixes() {
    const auto apob = amd_apob_fixture::container();
    const Bytes other{2,0,8,0,0,0,0,0};
    unsigned cases = 0;
    for (const unsigned declared : {24u,25u,31u,32u,39u,40u,48u}) {
        for (const unsigned support : {0u,1u,128u}) {
            const auto record = descriptor(declared, support);
            for (unsigned captured = 0; captured <= declared; ++captured) {
                for (unsigned offset : {0u,8u}) {
                    Bytes list(other.begin(), other.begin() + offset);
                    list.insert(list.end(), record.begin(), record.begin() + captured);
                    checkDescriptor(list, apob, offset, declared, captured, support);
                    ++cases;
                }
            }
        }
    }
    const auto second = descriptor(40, 128);
    for (unsigned declared = 8; declared < 40; ++declared) {
        auto first = descriptor(declared, 1);
        first.insert(first.end(), second.begin(), second.end());
        // The second record cannot complete the first record's GUID, size or pointer.
        checkDescriptor(first, apob, 0, declared, declared, 1);
        ++cases;
    }
    for (unsigned byte = 8; byte < 24; ++byte) {
        auto wrongGuid = descriptor(48, 128);
        wrongGuid[byte] ^= 1;
        wrongGuid.resize(40);
        const auto pair = compareAmdGraniteApobDescriptor(wrongGuid, apob);
        assert(pair.error == -EINVAL && !pair.descriptorFound && !pair.descriptorPrefix.capturedBytes);
        ++cases;
    }
    return cases;
}
}

int main() {
    Bytes config(GraniteShaperConfigurationBytes, 0);
    for (unsigned i = 0; i < 15; ++i)
        config[GraniteShaperBaselineOffset + i] = static_cast<std::uint8_t>(i * 7u);
    const auto preview = previewAmdCurveShaper(config);
    assert(!preview.error);
    checkAllMasks(preview);
    Bytes full(GraniteShaperMp5TableBytes, 0);
    for (unsigned cell = 0; cell < 15; ++cell)
        putCount(full, cell, preview.tiers[cell % 5][cell / 5].forwarded);
    const unsigned rejected = checkRejected(preview, full);
    assert(rejected == 152);
    const unsigned prefixes = checkHobPrefixes();
    std::cout << "32768 independent point-match patterns, " << rejected << " rejected Shaper inputs, "
              << prefixes << " APOB descriptor capture cases\n";
}
