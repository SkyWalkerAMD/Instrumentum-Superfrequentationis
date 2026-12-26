// SPDX-License-Identifier: GPL-2.0-only
#include "r4_x870e_a.h"
#include "amd_pm.h"
#include "amd_granite_core_status_vectors.h"
#include <cassert>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace octool::core;
namespace oracle = granite_core_status_fixture;

namespace {
using Bytes = std::vector<std::uint8_t>;
unsigned cases = 0;

Bytes firmwareFixture(const std::string &name) {
    const std::string source = __FILE__;
    const std::string folder = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream file(folder + "../../analysis/fixtures/granite-hob-pm-" + name, std::ios::binary);
    assert(file.good());
    return Bytes(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

void store(Bytes &bytes, unsigned at, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes.at(at + i) = std::uint8_t(value >> (8 * i));
}

void verifySources(const AmdGraniteHobPmTargetRow &view, unsigned row) {
    const unsigned sources[] = {0x12804, 0x12848, 0x8030, 0x1280c, 0x12810, 0x1287c,
                                0x128a8, 0x12f30, 0x12888, 0x12894, 0x11440, 0x19cfc};
    assert(!view.error && view.row == row && view.mp5SourceAddress == sources[row]);
    assert(view.accumulatorOffset == 0x240 + 4 * row);
    assert(view.postAverageMultiplier == (row == 11 ? 100u : 1u));
    if (row == 7) assert(std::strstr(view.sourceOperation, "16 bits"));
    else if (row == 8) assert(std::strstr(view.sourceOperation, "0x1302c"));
    else assert(!std::strcmp(view.sourceOperation, "binary32"));
    assert(!std::strcmp(view.legacyQuirk, row == 4 ? "granite_mp5_target_row4_retains_disabled_sensor" :
        row == 8 ? "granite_mp5_target_row8_retains_gated_counter" : ""));
}

void verifyOriginalFixtures() {
    // Exact binary32 outputs from the R3 PEI/MP5 replay for both target ranks.
    const std::uint32_t raw[2][12] = {
        {0x42450000u, 0x42454000u, 0x42470000u, 0x429fa000u, 0x42ab0000u, 0x42464000u,
         0x42468000u, 0x424dc000u, 0x42460001u, 0x42474000u, 0x42a34000u, 0x459baa00u},
        {0x42e28000u, 0x42e2a000u, 0x42e38000u, 0x430fd000u, 0x43158000u, 0x42e32000u,
         0x42e34000u, 0x42e6e000u, 0x42e30000u, 0x42e3a000u, 0x4311a000u, 0x4631d500u}
    };
    for (unsigned width : {1u, 2u}) {
        const std::string name = width == 1 ? "target1" : "dual";
        const auto hob = decodeAmdGraniteCoreStatus(firmwareFixture(name + ".hob"));
        const auto pm = firmwareFixture(name + ".pm");
        const unsigned version = width == 1 ? 0x620105 : 0x620205;
        const auto full = decodeAmdPm(pm, version);
        assert(full.firmwareCcds.size() == 12 * width);
        for (unsigned row = 0; row < 12; ++row) {
            const auto view = compareAmdGraniteHobPmTargetRow(hob, pm, version, row);
            verifySources(view, row);
            for (unsigned target = 0; target < 2; ++target) {
                const auto &cell = view.targets[target];
                if (width == 1 && target == 0) {
                    assert(cell.pmSlot == -1 && !cell.byteOffset && !cell.raw);
                    continue;
                }
                const unsigned rank = width == 1 ? 0 : target;
                const unsigned index = row * width + rank;
                assert(cell.pmSlot == int(rank) && cell.raw == raw[target][row]);
                assert(cell.byteOffset == (width == 1 ? 0x6f4 : 0x934) + 4 * index);
                assert(full.firmwareCcds[index].raw == cell.raw && full.firmwareCcds[index].offset == cell.byteOffset);
            }
            ++cases;
        }
    }
}

void verifyImportedWords() {
    // The single-target HOB with target 0 and all runtime-enable bits clear
    // retains its PM target position. The local-core rows carry different bits.
    const auto target0 = decodeAmdGraniteCoreStatus(oracle::bytes(oracle::vectors[3]));
    Bytes pm(1828, 0xaf);
    for (unsigned row = 0; row < 12; ++row) {
        const unsigned at = 0x6f4 + 4 * row;
        store(pm, at, 0x7f800001 + row);
        const auto view = compareAmdGraniteHobPmTargetRow(target0, pm, 0x620105, row);
        assert(!view.error && target0.targets[0].enabledMask == 0);
        assert(view.targets[0].pmSlot == 0 && view.targets[0].byteOffset == at);
        assert(view.targets[0].raw == 0x7f800001 + row && view.targets[1].pmSlot == -1);
        ++cases;
    }
    const auto dual = decodeAmdGraniteCoreStatus(oracle::bytes(oracle::vectors[0]));
    pm.resize(2452);
    for (std::uint32_t word : {0u, 0x80000000u, 0x7f800000u, 0xff800000u, 0x7fc12345u, 0xffffffffu}) {
        store(pm, 0x98c, word);
        store(pm, 0x990, word);
        const auto row = compareAmdGraniteHobPmTargetRow(dual, pm, 0x620205, 11);
        assert(!row.error && row.targets[0].raw == word && row.targets[1].raw == word);
        assert(row.targets[1].byteOffset == row.targets[0].byteOffset + 4);
        ++cases;
    }
}

void rejected(const AmdGraniteHobPmTargetRow &result, int error) {
    assert(result.error == error && result.detail[0]);
    assert(!result.row && !result.mp5SourceAddress && !result.accumulatorOffset && !result.postAverageMultiplier);
    assert(!result.sourceOperation[0] && !result.legacyQuirk[0]);
    for (const auto &cell : result.targets) assert(cell.pmSlot == -1 && !cell.byteOffset && !cell.raw);
    ++cases;
}

void verifyBounds() {
    const auto single = decodeAmdGraniteCoreStatus(oracle::bytes(oracle::vectors[1]));
    const auto dual = decodeAmdGraniteCoreStatus(oracle::bytes(oracle::vectors[0]));
    const auto empty = decodeAmdGraniteCoreStatus(oracle::bytes(oracle::vectors[2]));
    for (unsigned version : {0x620105u, 0x620205u}) {
        const auto &hob = version == 0x620105 ? single : dual;
        const auto tableLength = amdPmTableSize(version);
        Bytes pm;
        for (unsigned length = 0; length < tableLength; ++length) {
            rejected(compareAmdGraniteHobPmTargetRow(hob, pm, version, 11), -EMSGSIZE);
            pm.push_back(0);
        }
        pm.push_back(0);
        rejected(compareAmdGraniteHobPmTargetRow(hob, pm, version, 0), -EMSGSIZE);
    }
    const Bytes pm(1828);
    rejected(compareAmdGraniteHobPmTargetRow({}, pm, 0x620105, 0), -EINVAL);
    rejected(compareAmdGraniteHobPmTargetRow(empty, pm, 0x620105, 0), -EINVAL);
    rejected(compareAmdGraniteHobPmTargetRow(single, pm, 0x620205, 1), -EINVAL);
    rejected(compareAmdGraniteHobPmTargetRow(dual, pm, 0x620105, 0), -EINVAL);
    rejected(compareAmdGraniteHobPmTargetRow(single, pm, 0x730204, 0), -ENOTSUP);
    rejected(compareAmdGraniteHobPmTargetRow(single, pm, 0, 0), -ENOTSUP);
    for (unsigned row : {12u, 17u, UINT32_MAX})
        rejected(compareAmdGraniteHobPmTargetRow(single, pm, 0x620105, row), -EINVAL);
}
}

int main() {
    verifyOriginalFixtures();
    verifyImportedWords();
    verifyBounds();
    std::cout << cases << " Granite target-row comparisons passed\n";
}
