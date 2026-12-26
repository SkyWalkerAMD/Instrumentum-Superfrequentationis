// SPDX-License-Identifier: GPL-2.0-only
#include "r4_z790_b.h"
#include "bounded_json.h"
#include <array>
#include <cassert>
#include <cerrno>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>

using namespace octool::core;

namespace {
const char *const names[] = {"TCL", "tRCD", "tRP", "tRAS"};
const unsigned indices[] = {0x11, 0x07, 0x06, 0x07};
const unsigned lows[] = {16, 19, 0, 10};
const unsigned widths[] = {7, 8, 8, 9};
const std::uint64_t busy = UINT64_C(1) << 63;

std::string hexWord(std::uint64_t value) {
    std::ostringstream stream;
    stream << "\"0x" << std::hex << std::setfill('0') << std::setw(16) << value << '"';
    return stream.str();
}

std::string tx(unsigned row, unsigned target, const std::vector<std::uint64_t> &reads,
               bool readError = false) {
    const std::uint64_t command = 0x8000001eu | target << 16 | indices[row] << 8;
    std::string out = "{\"field\":\"" + std::string(names[row]) + "\",\"request\":" +
                      hexWord(command << 32) + ",\"reads\":[";
    for (std::size_t i = 0; i < reads.size(); ++i) {
        if (i) out += ',';
        out += hexWord(reads[i]);
    }
    return out + (readError ? "],\"read_error\":true}" : "]}");
}

std::string snapshot(const std::vector<std::string> &transactions, unsigned mask = 1,
                     unsigned selectedRow = 0) {
    std::string out = "{\"format\":\"octool-intel-adl-primary-v1\",\"cpu\":\"intel-06_b7\","
                      "\"host_bridge\":\"8086:a700\",\"rtl\":[";
    for (unsigned slot = 0; slot < 4; ++slot) {
        if (slot) out += ',';
        out += hexWord(mask & (1u << slot) ? UINT64_C(0xff19ff19ff19ff00)
                                           : UINT64_C(0x19ff19ff19ff19ff));
    }
    out += "],\"selected_row\":" + std::to_string(selectedRow) + ",\"transactions\":[";
    for (std::size_t i = 0; i < transactions.size(); ++i) {
        if (i) out += ',';
        out += transactions[i];
    }
    return out + "]}";
}

std::vector<std::string> firstRows(unsigned count, unsigned target = 1) {
    std::vector<std::string> transactions;
    for (unsigned i = 0; i < count; ++i) transactions.push_back(tx(i, target, {0}));
    return transactions;
}

IntelMemorySnapshot atRow(unsigned row, const std::vector<std::uint64_t> &reads,
                          bool readError = false) {
    auto prefix = firstRows(row);
    prefix.push_back(tx(row, 1, reads, readError));
    return parseIntelMemoryCapture(snapshot(prefix));
}

unsigned fixtureAndRoundTrip() {
    const std::string source = __FILE__;
    const auto testDir = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream file(testDir + "../../analysis/fixtures/z790-adl-primary-simulated.json", std::ios::binary);
    assert(file.is_open());
    const std::string json{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    const auto sample = parseIntelMemoryCapture(json);
    assert(sample.valid && sample.offline && sample.adlMailbox && sample.adlTargetId == 3);
    assert(sample.values.size() == 4 && sample.adlPresenceMask == 6);
    const unsigned expected[] = {53, 85, 57, 326};
    for (unsigned i = 0; i < 4; ++i) {
        assert(!sample.values[i].error && sample.values[i].encoded == expected[i]);
        assert(sample.adlResults[i].originalDisplayReached);
    }
    assert(sample.adl.transactions[1].request == sample.adl.transactions[3].request);
    assert(sample.adlResults[1].lastReply != sample.adlResults[3].lastReply);
    const auto rendered = intelMemoryJson(sample);
    const auto fields = capture_json::Parser(rendered).parse().at("fields").items;
    assert(fields.size() == 4);
    for (unsigned i = 0; i < 4; ++i) {
        assert(fields[i].at("name").text == names[i]);
        assert(fields[i].at("display").text == std::to_string(expected[i]));
    }
    assert(intelMemoryJson(parseIntelMemoryCapture(rendered)) == rendered);
    const auto envelope = "{\"schema_version\":1,\"ok\":true,\"error\":0,\"command\":\"intel-memory-decode\","
                          "\"data\":{\"memory\":" + rendered + "}}";
    assert(intelMemoryJson(parseIntelMemoryCapture(envelope)) == rendered);
    return 3; // Raw fixture, saved snapshot, wrapped CLI report.
}

unsigned allFieldEncodings() {
    unsigned cases = 0;
    for (unsigned row = 0; row < 4; ++row) {
        const auto mask = (1u << widths[row]) - 1u;
        for (unsigned value = 0; value <= mask; ++value) {
            // Every adjacent bit is set, including the other disjoint index-7 field.
            const std::uint32_t raw = ~(mask << lows[row]) | value << lows[row];
            const auto s = atRow(row, {raw});
            assert(s.valid && !s.values[row].error && s.values[row].encoded == value);
            assert(s.adlResults[row].lastReply == raw && s.adlResults[row].originalDisplayReached);
            ++cases;
        }
    }
    return cases;
}

unsigned selectedTargets() {
    const unsigned ids[] = {1, 3, 2, 4};
    unsigned cases = 0;
    for (unsigned mask = 0; mask < 16; ++mask) {
        unsigned row = 0;
        for (unsigned slot = 0; slot < 4; ++slot) {
            if (!(mask & (1u << slot))) continue;
            const auto s = parseIntelMemoryCapture(snapshot(firstRows(4, ids[slot]), mask, row++));
            assert(s.valid && s.adlTargetId == ids[slot] && s.adlPresenceMask == mask);
            assert(s.target.controller == slot / 2 && s.target.channel == slot % 2);
            ++cases;
        }
        while (row < 4) {
            const auto s = parseIntelMemoryCapture(snapshot({}, mask, row++));
            assert(!s.valid && s.error == -ENODEV);
            ++cases;
        }
    }
    return cases;
}

unsigned pollOutcomes() {
    unsigned cases = 0;
    for (unsigned row = 0; row < 4; ++row) {
        const std::uint32_t raw = 37u << lows[row];
        for (unsigned pending : {0u, 1u, 99u, 100u, 101u}) {
            std::vector<std::uint64_t> reads(pending, busy | raw);
            const auto s = atRow(row, reads);
            assert(s.valid && s.adlResults[row].hasReply == (pending != 0));
            assert(s.adlResults[row].originalDisplayReached == (pending == 101));
            assert(s.values[row].error == (pending == 101 ? -ETIMEDOUT : -ENODATA));
            const auto field = capture_json::Parser(intelMemoryJson(s)).parse().at("fields").items[row];
            assert(field.at("confirmed").text == "false");
            if (pending == 101) assert(field.at("display").text == "37");
            else assert(field.at("display").kind == capture_json::Json::Null);
            ++cases;
            if (pending == 101) continue;
            reads.push_back(raw);
            const auto done = atRow(row, reads);
            assert(done.valid && !done.values[row].error && done.values[row].encoded == 37);
            assert(done.adlResults[row].originalDisplayReached);
            ++cases;
        }
        const auto error = atRow(row, {busy | raw}, true);
        assert(error.valid && error.values[row].error == -EIO && !error.adlResults[row].originalDisplayReached);
        const auto code = atRow(row, {UINT64_C(0x5a00000000) | raw});
        assert(code.valid && code.values[row].error == -EIO && code.adlResults[row].originalDisplayReached);
        assert(code.values[row].encoded == 37);
        cases += 2;
    }
    return cases;
}

unsigned sequenceAndFailures() {
    unsigned cases = 0;
    for (unsigned row = 0; row < 4; ++row) {
        auto prefix = firstRows(row);
        auto wrongOrder = prefix;
        wrongOrder.push_back(tx((row + 1) % 4, 1, {0}));
        assert(parseIntelMemoryCapture(snapshot(wrongOrder)).error == -EINVAL);
        auto wrongTarget = prefix;
        wrongTarget.push_back(tx(row, 3, {0}));
        assert(parseIntelMemoryCapture(snapshot(wrongTarget)).error == -EINVAL);
        assert(atRow(row, {0, 0}).error == -EINVAL);
        assert(atRow(row, std::vector<std::uint64_t>(102, busy)).error == -EINVAL);
        cases += 4;
        if (row == 3) continue;
        for (unsigned polls : {0u, 1u, 100u, 101u}) {
            auto next = prefix;
            next.push_back(tx(row, 1, std::vector<std::uint64_t>(polls, busy | 0x45u)));
            next.push_back(tx(row + 1, 1, {0}));
            const auto s = parseIntelMemoryCapture(snapshot(next));
            if (polls == 101) assert(s.valid && s.values[row].error == -ETIMEDOUT && !s.values[row + 1].error);
            else assert(!s.valid && s.error == -EINVAL);
            ++cases;
        }
    }
    auto swapped = firstRows(4);
    std::swap(swapped[1], swapped[3]); // Identical command, distinct row and response.
    assert(parseIntelMemoryCapture(snapshot(swapped)).error == -EINVAL);
    return cases + 1;
}
}

int main() {
    const auto fixture = fixtureAndRoundTrip();
    const auto encodings = allFieldEncodings();
    const auto selection = selectedTargets();
    const auto polls = pollOutcomes();
    const auto ordering = sequenceAndFailures();
    std::cout << "Z790 primary mailbox: fixture " << fixture << ", encodings " << encodings
              << ", selection " << selection << ", polling " << polls << ", ordering " << ordering
              << ", total " << fixture + encodings + selection + polls + ordering << '\n';
}
