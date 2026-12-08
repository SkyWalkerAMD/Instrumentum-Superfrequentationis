// SPDX-License-Identifier: GPL-2.0-only
#include "r4_x870e_b.h"
#include "amd_apob_fixture.h"
#include "bounded_json.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <iostream>

using namespace octool::core;
using Bytes = std::vector<std::uint8_t>;
using amd_apob_fixture::word;

namespace {
const std::uint8_t guid[] = {
    0xf3, 0x74, 0xb1, 0x30, 0x12, 0x77, 0xca, 0x4c,
    0xbd, 0x13, 0xd0, 0xb8, 0xa8, 0x80, 0x19, 0x97
};

Bytes descriptor(std::uint8_t support, std::uint32_t size, std::uint64_t pointer,
                 unsigned hobBytes = 40) {
    Bytes b(hobBytes, 0);
    word(b, 0, 4u | (hobBytes << 16));
    std::copy(guid, guid + 16, b.begin() + 8);
    b[24] = support;
    word(b, 28, size);
    word(b, 32, std::uint32_t(pointer));
    word(b, 36, std::uint32_t(pointer >> 32));
    return b;
}

void append(Bytes &a, const Bytes &b) { a.insert(a.end(), b.begin(), b.end()); }

void rejected(const AmdGraniteApobPair &p, int code, bool descriptorFound) {
    assert(p.error == code && p.topology.error == code && !p.detail.empty());
    assert(p.descriptorFound == descriptorFound && !p.sameBootVerified);
    assert(p.topology.groups.empty() && p.topology.referenceRoutes.empty());
}

unsigned supportAndDeclaredSizes(const Bytes &apob) {
    unsigned cases = 0;
    const std::uint64_t pointer = UINT64_C(0x0000000100310000);
    for (unsigned byte = 0; byte < 256; ++byte) {
        auto b = descriptor(std::uint8_t(byte), UINT32_MAX, pointer);
        const auto p = compareAmdGraniteApobDescriptor(b, apob);
        assert(p.descriptorFound && p.support == byte && p.pointer == pointer && !p.sameBootVerified);
        if (!byte) rejected(p, -ENOENT, true);
        else assert(!p.error && p.topology.instance == 0x102 && p.topology.recordOffset == 80);
        ++cases;
    }
    for (std::uint32_t size : {0u, 1u, 583u, 584u, 585u, UINT32_MAX}) {
        for (unsigned hobLength : {40u, 48u, 0x1018u}) {
            // Extra GUID-HOB payload bytes occur in the firmware producer's allocation.
            const auto p = compareAmdGraniteApobDescriptor(descriptor(0x80, size, pointer, hobLength), apob);
            assert(!p.error && p.capturedBytes == apob.size() && p.declaredBytes == size);
            const auto json = capture_json::Parser(amdGraniteApobPairJson(p), 4096).parse();
            assert(json.at("pointer").text == "0x0000000100310000");
            assert(json.at("size_matches").text == (size == apob.size() ? "true" : "false"));
            assert(json.at("same_boot_verified").text == "false" && json.at("pointer_dereferenced").text == "false");
            ++cases;
        }
    }
    return cases;
}

unsigned firstMatchingDescriptor(const Bytes &apob) {
    unsigned cases = 0;
    const Bytes unrelated{2,0,8,0,0,0,0,0};
    const Bytes end{0xff,0xff,8,0,0,0,0,0};
    const auto good = descriptor(2, 7, UINT64_C(0xfffffffffff10000));
    const auto off = descriptor(0, 1, 1);
    const auto noPointer = descriptor(1, 3, 0);
    auto wrong = good;
    wrong[23] ^= 0x80;
    Bytes list = unrelated;
    append(list, wrong);
    append(list, good);
    append(list, off);
    auto result = compareAmdGraniteApobDescriptor(list, apob);
    assert(!result.error && result.descriptorOffset == 48 && result.pointer == UINT64_C(0xfffffffffff10000));
    ++cases;
    list = off; append(list, good);
    rejected(compareAmdGraniteApobDescriptor(list, apob), -ENOENT, true); ++cases;
    list = noPointer; append(list, good);
    rejected(compareAmdGraniteApobDescriptor(list, apob), -EINVAL, true); ++cases;
    list = end; append(list, good);
    rejected(compareAmdGraniteApobDescriptor(list, apob), -ENOENT, false); ++cases;
    list = wrong; append(list, end);
    rejected(compareAmdGraniteApobDescriptor(list, apob), -ENOENT, false); ++cases;
    list = good; append(list, Bytes{4,0,0xff});
    result = compareAmdGraniteApobDescriptor(list, apob);
    assert(!result.error && result.descriptorOffset == 0); ++cases;
    return cases;
}

unsigned missingHobBytes(const Bytes &apob) {
    unsigned cases = 0;
    const auto good = descriptor(1, 584, 0x310000);
    for (unsigned n = 0; n < 40; ++n) {
        const Bytes truncated(good.begin(), good.begin() + n);
        const auto p = compareAmdGraniteApobDescriptor(truncated, apob);
        rejected(p, -EINVAL, false);
        const auto json = capture_json::Parser(amdGraniteApobPairJson(p), 4096).parse();
        assert(!json.has("descriptor_offset") && !json.has("size_matches") && !json.has("pointer"));
        ++cases;
    }
    for (unsigned n = 8; n < 40; ++n) {
        // A second valid descriptor must not supply the first one's missing fields.
        Bytes b(good.begin(), good.begin() + n);
        word(b, 0, 4u | (n << 16)); append(b, good);
        rejected(compareAmdGraniteApobDescriptor(b, apob), -EINVAL, false);
        ++cases;
    }
    for (unsigned n = 0; n < 8; ++n) {
        Bytes b = good;
        word(b, 0, 2u | (n << 16));
        rejected(compareAmdGraniteApobDescriptor(b, apob), -EINVAL, false);
        ++cases;
    }
    const std::size_t limit = 1024u * 1024u;
    Bytes b(limit + 1, 0);
    std::copy(good.begin(), good.end(), b.begin());
    rejected(compareAmdGraniteApobDescriptor(b, apob), -EFBIG, false); ++cases;
    b.pop_back();
    assert(!compareAmdGraniteApobDescriptor(b, apob).error); ++cases;
    return cases;
}

unsigned containerBoundaries(const Bytes &apob) {
    unsigned cases = 0;
    const auto hob = descriptor(1, 0, 0x310000);
    for (std::size_t n = 0; n < apob.size(); ++n) {
        const Bytes truncated(apob.begin(), apob.begin() + n);
        const auto p = compareAmdGraniteApobDescriptor(hob, truncated);
        rejected(p, -EINVAL, true);
        assert(p.capturedBytes == n);
        ++cases;
    }
    rejected(compareAmdGraniteApobDescriptor(hob, amd_apob_fixture::record()), -EINVAL, true); ++cases;
    rejected(compareAmdGraniteApobDescriptor(hob, Bytes(1024u * 1024u + 1, 0)), -EFBIG, true); ++cases;
    Bytes badVersion = apob;
    word(badVersion, 4, 4);
    rejected(compareAmdGraniteApobDescriptor(hob, badVersion), -ENOTSUP, true); ++cases;
    Bytes trailing = apob;
    word(trailing, 548, 0);
    rejected(compareAmdGraniteApobDescriptor(hob, trailing), -EINVAL, true); ++cases;
    const std::uint32_t id = 0x102, other = 0x103;
    const auto same = amd_apob_fixture::container(true);
    rejected(compareAmdGraniteApobDescriptor(hob, same, &id), -EEXIST, true); ++cases;
    rejected(compareAmdGraniteApobDescriptor(hob, same, &other), -ENOENT, true); ++cases;
    Bytes different = same;
    word(different, 536 + 8, other);
    auto p = compareAmdGraniteApobDescriptor(hob, different, &other);
    assert(!p.error && p.topology.recordOffset == 536 && p.topology.instance == other); ++cases;
    // Identical descriptor and file size can accompany different stored values.
    Bytes changed = apob;
    changed[80 + 0x30] = 3;
    const auto first = compareAmdGraniteApobDescriptor(hob, apob, &id);
    const auto second = compareAmdGraniteApobDescriptor(hob, changed, &id);
    assert(!first.error && !second.error && first.capturedBytes == second.capturedBytes);
    assert(first.pointer == second.pointer && !first.sameBootVerified && !second.sameBootVerified);
    assert(first.topology.groups[0].storedId == 8 && second.topology.groups[0].storedId == 3); ++cases;
    return cases;
}
}

int main() {
    const auto apob = amd_apob_fixture::container();
    const unsigned support = supportAndDeclaredSizes(apob);
    const unsigned ordering = firstMatchingDescriptor(apob);
    const unsigned hob = missingHobBytes(apob);
    const unsigned container = containerBoundaries(apob);
    std::cout << "support-size=" << support << " first-match=" << ordering << " hob-bounds=" << hob
              << " container=" << container << " total=" << support + ordering + hob + container << '\n';
}
