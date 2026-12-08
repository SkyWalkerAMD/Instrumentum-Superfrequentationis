// SPDX-License-Identifier: GPL-2.0-only
#include "bounded_json.h"
#include "r7_x870e_d.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>

namespace {
using namespace octool::core;
using capture_json::Json;
using Bytes = std::vector<std::uint8_t>;
const std::string fixtureDir = "analysis/fixtures/";

std::string file(const std::string &relative) {
    const std::string source = __FILE__;
    std::ifstream in(source.substr(0, source.find_last_of("/\\") + 1) + "../../" + relative, std::ios::binary);
    assert(in);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

Bytes fixture(const std::string &name) {
    const auto bytes = file(fixtureDir + name);
    return {bytes.begin(), bytes.end()};
}

Json parse(const std::string &text) {
    return capture_json::Parser(text, 262144, 32768).parse();
}

void sameValue(const Json &actual, const Json &expected) {
    assert(actual.kind == expected.kind && actual.kind != Json::Object);
    assert(actual.text == expected.text && actual.items.size() == expected.items.size());
    for (std::size_t i = 0; i < actual.items.size(); ++i) sameValue(actual.items[i], expected.items[i]);
}

void word64(Bytes &bytes, std::size_t at, std::uint64_t value) {
    for (unsigned i = 0; i < 8; ++i) {
        bytes.at(at + i) = static_cast<std::uint8_t>(value & 0xff);
        value >>= 8;
    }
}

struct Corpus {
    const Bytes targetOne = fixture("r7-x870e-d-mixed-target1-first.hoblist");
    const Bytes dual = fixture("r7-x870e-d-mixed-dual-first.hoblist");
    std::map<std::string, Bytes> records;
    Corpus() {
        assert(targetOne.size() == 9440 && dual.size() == 9440);
        const auto first = targetOne.begin();
        records["C1"] = Bytes(first + 136, first + 664);
        records["A0"] = Bytes(first + 664, first + 4784);
        records["C0"] = Bytes(first + 4784, first + 5312);
        records["A1"] = Bytes(first + 5312, first + 9432);
        records["Aoff"] = records.at("A0");
        std::fill(records.at("Aoff").begin() + 24, records.at("Aoff").begin() + 40, std::uint8_t{0});
    }
    Bytes list(const std::string &order) const {
        // The fixed prefix includes a complete PHIT, two near-match GUIDs and a CPU HOB.
        Bytes bytes(targetOne.begin(), targetOne.begin() + 136);
        std::istringstream ids(order);
        std::string id;
        while (std::getline(ids, id, '-')) {
            const auto &record = records.at(id);
            bytes.insert(bytes.end(), record.begin(), record.end());
        }
        const std::uint64_t endAddress = 0x500000 + bytes.size();
        word64(bytes, 40, endAddress + 8);
        word64(bytes, 48, endAddress);
        bytes.insert(bytes.end(), targetOne.end() - 8, targetOne.end());
        return bytes;
    }
};

void checkReference(const GraniteHobLookups &pair, const Json &ref, const Json &report) {
    assert(!pair.error);
    const Json output = parse(graniteHobLookupsJson(pair));
    sameValue(output.at("captured_bytes"), ref.at("bytes"));
    assert(pair.endOffset + 8 == pair.capturedBytes);
    assert(capture_json::uint(output.at("end_offset"), 65535) == pair.endOffset);
    const auto &core = output.at("core_status"), &descriptor = output.at("apob_descriptor");
    sameValue(core.at("record_offset"), ref.at("first_core_offset"));
    sameValue(core.at("guid_comparisons"), ref.at("core_guid_comparisons"));
    sameValue(descriptor.at("record_offset"), ref.at("first_apob_offset"));
    sameValue(descriptor.at("guid_comparisons"), ref.at("apob_guid_comparisons"));
    sameValue(descriptor.at("loaded_address"), ref.at("loaded_descriptor_address"));
    const auto &coreId = ref.at("first_core"), &descriptorId = ref.at("first_apob");
    assert(capture_json::equals(core.at("found"), Json::Boolean, coreId.kind == Json::String ? "true" : "false"));
    assert(capture_json::equals(descriptor.at("found"), Json::Boolean, descriptorId.kind == Json::String ? "true" : "false"));
    if (coreId.kind == Json::String) {
        const auto &native = report.at("observed_core_projections").members.at(coreId.text);
        sameValue(core.at("presence_mask"), native.at("present_mask"));
        sameValue(core.at("target_local_states"), native.at("target_local_states"));
    } else {
        assert(core.at("presence_mask").kind == Json::Null && core.at("target_local_states").kind == Json::Null);
    }
    if (descriptorId.kind == Json::String) {
        const auto &native = report.at("observed_apob_projections").members.at(descriptorId.text);
        sameValue(descriptor.at("support_byte"), native.at("supported"));
        sameValue(descriptor.at("declared_bytes"), native.at("file_declared_bytes"));
        sameValue(descriptor.at("recorded_address"), native.at("file_recorded_address"));
        sameValue(descriptor.at("loaded_address"), native.at("native_loaded_address"));
    } else {
        for (const auto *key : {"support_byte", "declared_bytes", "recorded_address", "loaded_address"})
            assert(descriptor.at(key).kind == Json::Null);
    }
    for (const auto *key : {"same_boot_verified", "mp5_commit_verified", "physical_core_binding_verified",
                            "installed_dxe_provider_verified", "pointer_dereferenced", "hardware_accessed"})
        assert(capture_json::equals(output.at(key), Json::Boolean, "false"));
}

void compareOriginalCases(const Corpus &corpus) {
    const auto ref = parse(file("docs/validation/r7-x870e-d-rea.json"));
    const std::map<std::string, std::string> special{
        {"core-only", "C1-C0"}, {"descriptor-only", "A1-A0"}, {"foreign-guids-only", ""},
        {"disabled-first", "Aoff-C0-A0-C1"}, {"disabled-later", "A1-C1-Aoff-C0"}
    };
    unsigned permutations = 0, controls = 0;
    std::size_t coreComparisons = 0, descriptorComparisons = 0;
    for (const auto &item : ref.at("cases").items) {
        const auto &name = item.at("name").text;
        const auto it = special.find(name);
        const auto bytes = corpus.list(it == special.end() ? name : it->second);
        if (it == special.end()) ++permutations;
        else ++controls;
        if (name == "C1-A0-C0-A1") assert(bytes == corpus.targetOne);
        if (name == "A1-C0-A0-C1") assert(bytes == corpus.dual);
        const auto pair = inspectGraniteHobLookups(bytes);
        checkReference(pair, item, ref);
        coreComparisons += pair.coreGuidOffsets.size();
        descriptorComparisons += pair.descriptorGuidOffsets.size();
    }
    assert(permutations == 24 && controls == 5);
    std::cout << "Original lookup cases " << permutations << " duplicate permutations + " << controls
              << " controls. GUID comparisons " << coreComparisons << " PEI / " << descriptorComparisons << " DXE.\n";
}

void existingEntries(const Corpus &corpus) {
    const auto container = fixture("granite-apob-pair-r4.apob");
    const std::uint32_t instance = 0x102;
    for (const auto *bytes : {&corpus.targetOne, &corpus.dual}) {
        const auto pair = inspectGraniteHobLookups(*bytes);
        const auto core = locateAmdGraniteCoreStatus(*bytes);
        const auto apob = compareAmdGraniteApobDescriptor(*bytes, container, &instance);
        assert(!pair.error && !core.error && core.status.valid && !apob.error && apob.descriptorFound);
        assert(core.recordOffset == pair.coreOffset && core.status.presenceMask == pair.coreStatus.presenceMask);
        for (std::size_t i = 0; i < core.status.targets.size(); ++i)
            assert(core.status.targets[i].states == pair.coreStatus.targets[i].states);
        assert(apob.descriptorOffset == pair.descriptor.offset && apob.support == pair.descriptor.support);
        assert(apob.declaredBytes == pair.descriptor.declaredBytes && apob.pointer == pair.descriptor.pointer);
        assert(apob.topology.instance == instance && apob.capturedBytes == 488 && !apob.sameBootVerified);
        if (bytes == &corpus.dual) assert(apob.declaredBytes == 536);
        const auto summary = graniteHobLookupsSummary(pair);
        assert(summary.find(bytes == &corpus.targetOne ? "byte 136, target mask 2" : "byte 4256, target mask 3") != std::string::npos);
        assert(summary.find(bytes == &corpus.targetOne ? "0x23400000" : "0x123400000") != std::string::npos);
    }
}

unsigned completeFileBoundaries(Corpus corpus) {
    unsigned count = 0;
    const auto reject = [&](const Bytes &wire, int error = -EINVAL) {
        const auto pair = inspectGraniteHobLookups(wire);
        assert(pair.error == error && pair.capturedBytes == wire.size() && pair.endOffset == 0);
        assert(!pair.coreStatus.valid && !pair.descriptor.capturedBytes);
        assert(pair.coreGuidOffsets.empty() && pair.descriptorGuidOffsets.empty() && graniteHobLookupsJson(pair) == "null");
        assert(!graniteHobLookupsSummary(pair).empty());
        ++count;
    };
    reject({});
    reject(corpus.records.at("C1"));
    reject(Bytes(GraniteHobListMaxBytes + 1), -EFBIG);
    auto wire = corpus.targetOne;
    wire.pop_back();
    reject(wire);
    wire = corpus.targetOne;
    wire.push_back(0);
    reject(wire);
    wire = corpus.targetOne;
    wire[4] = 1;
    reject(wire);
    wire = corpus.targetOne;
    wire[58] = 31;
    reject(wire);
    wire[58] = 16;
    reject(wire);
    wire = corpus.targetOne;
    wire[136 + 24] = 3;
    reject(wire); // A later valid duplicate cannot replace the selected core-status HOB.
    auto &shortDescriptor = corpus.records.at("A0");
    shortDescriptor.resize(32);
    shortDescriptor[2] = 32;
    shortDescriptor[3] = 0;
    reject(corpus.list("A0-C1-A1"));
    return count;
}

void acceptedBoundaries(Corpus corpus) {
    // File metadata is still available when support suppresses the DXE load.
    auto &disabled = corpus.records.at("Aoff");
    word64(disabled, 32, UINT64_C(0x123400000));
    const auto blocked = inspectGraniteHobLookups(corpus.list("Aoff-C1-A1"));
    assert(!blocked.error);
    const auto descriptor = parse(graniteHobLookupsJson(blocked)).at("apob_descriptor");
    assert(descriptor.at("recorded_address").text == "0x123400000" && descriptor.at("loaded_address").kind == Json::Null);
    assert(graniteHobLookupsSummary(blocked).find("skips the DXE address load") != std::string::npos);

    // The later core payload is opaque once the first core match has been selected.
    auto wire = corpus.targetOne;
    wire[4784 + 24] = 0;
    assert(graniteHobLookupsJson(inspectGraniteHobLookups(wire)) == graniteHobLookupsJson(inspectGraniteHobLookups(corpus.targetOne)));

    // Fill an exactly 1 MiB complete list with aligned, unrelated GUID HOBs.
    wire.assign(corpus.targetOne.begin(), corpus.targetOne.begin() + 56);
    std::size_t foreign = 0;
    while (wire.size() < GraniteHobListMaxBytes - 8) {
        const auto length = std::min<std::size_t>(65528, GraniteHobListMaxBytes - 8 - wire.size());
        assert(length >= 24 && length % 8 == 0);
        const auto at = wire.size();
        wire.resize(at + length, 0);
        wire[at] = 4;
        wire[at + 2] = static_cast<std::uint8_t>(length & 255);
        wire[at + 3] = static_cast<std::uint8_t>(length >> 8);
        std::copy(corpus.targetOne.begin() + 64, corpus.targetOne.begin() + 80, wire.begin() + static_cast<Bytes::difference_type>(at + 8));
        ++foreign;
    }
    word64(wire, 16, 0x500000 + GraniteHobListMaxBytes);
    word64(wire, 32, 0x500000 + GraniteHobListMaxBytes);
    word64(wire, 40, 0x500000 + GraniteHobListMaxBytes);
    word64(wire, 48, 0x500000 + GraniteHobListMaxBytes - 8);
    wire.insert(wire.end(), corpus.targetOne.end() - 8, corpus.targetOne.end());
    const auto full = inspectGraniteHobLookups(wire);
    assert(!full.error && full.endOffset + 8 == GraniteHobListMaxBytes);
    assert(!full.coreStatus.valid && !full.descriptor.capturedBytes);
    assert(full.coreGuidOffsets.size() == foreign && full.descriptorGuidOffsets == full.coreGuidOffsets);
    assert(graniteHobLookupsSummary(full).find("total)") != std::string::npos);
    assert(parse(graniteHobLookupsJson(full)).at("core_status").at("guid_comparisons").items.size() == foreign);
}
} // namespace

int main() {
    const Corpus corpus;
    compareOriginalCases(corpus);
    existingEntries(corpus);
    const auto rejected = completeFileBoundaries(corpus);
    assert(rejected == 10);
    acceptedBoundaries(corpus);
    std::cout << "Two 9440-byte files through both existing core entries, 3 accepted file boundaries, "
              << rejected << " rejected file inputs.\n";
}
