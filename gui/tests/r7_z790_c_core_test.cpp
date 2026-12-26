// SPDX-License-Identifier: GPL-2.0-only
#include "r7_z790_c.h"
#include "bounded_json.h"

#include <array>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>

using namespace octool::core;
namespace {
using capture_json::Json;
constexpr std::size_t RowCount = 44;
const char *const channelNames[] = {"MC0 CH0", "MC1 CH0", "MC0 CH1", "MC1 CH1"};
const char *const fixtureStems[] = {"mc0-ch0", "mc1-ch0", "mc0-ch1", "mc1-ch1", "retained"};
unsigned directAccepted = 0, directRejected = 0, publicAccepted = 0, publicRejected = 0;
unsigned originalRows = 0, emptyPages = 0, retainedPages = 0, replacements = 0, syntheticRows = 0;

void expect(bool ok, const char *message) {
    if (!ok) throw std::runtime_error(message);
}

std::string fileText(const std::string &relative) {
    const std::string source = __FILE__;
    const auto path = source.substr(0, source.find_last_of("/\\") + 1) + "../../" + relative;
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot open " + path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string fixture(unsigned index) {
    return fileText(std::string("analysis/fixtures/r7-z790-c-adl-times-") + fixtureStems[index] + ".json");
}

Json parse(const std::string &text) { return capture_json::Parser(text).parse(); }

BoardPanelResult decode(const Json &inputs, const std::map<std::string, std::string> *edits = nullptr) {
    BoardPanelResult result;
    result.board = "z790";
    result.pciVendor = 0x8086;
    result.action = "adl-times-channel-report";
    decodeR7Z790C(inputs, result, edits);
    ++directAccepted;
    return result;
}

void reject(const Json &inputs, const std::map<std::string, std::string> *edits = nullptr) {
    try {
        decode(inputs, edits);
    } catch (const std::invalid_argument &) {
        ++directRejected;
        return;
    }
    throw std::runtime_error("An invalid ADL Times capture was accepted");
}

void publication(const BoardPanelResult &r, unsigned requested, const char *state, std::size_t prefix) {
    expect(!r.error && r.panel == "ADL Times" && r.panelTextEdits.empty(), "Expected a read-only report");
    expect(r.fields.size() >= 2 && r.fields[0].control == "requested_target" &&
           r.fields[0].raw == std::to_string(requested) && r.fields[0].display == channelNames[requested-1],
           "Incorrect requested channel");
    expect(r.fields[1].control == "capture_state" && r.fields[1].display == state &&
           r.fields[1].raw == std::to_string(prefix), "Incorrect report publication state");
}

void matchesReport(const BoardPanelResult &r, const Json &expected, const Json &page) {
    const auto target = capture_json::uint(expected.at("target"), 4);
    expect(target >= 1 && r.fields.size() == 3 + RowCount && r.fields[2].control == "displayed_target" &&
           r.fields[2].raw == std::to_string(target) && r.fields[2].display == channelNames[target - 1],
           "Incorrect displayed channel or report length");
    const auto &rows = expected.at("rows").items;
    expect(rows.size() == RowCount && page.at("rows").items.size() == RowCount, "Incomplete reference table");
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &actual = r.fields[i + 3];
        expect(actual.control == "report_row_" + std::to_string(i) && actual.visible &&
               actual.label == rows[i].at("label").text && actual.display == rows[i].at("value").text &&
               actual.raw == page.at("rows").items[i].at("ready_low").text, "ADL Times row differs from capture");
    }
}

void publicExamples(const Json &oracle) {
    for (unsigned i = 0; i < 5; ++i) {
        const auto text = fixture(i);
        const auto inputs = parse(text).at("inputs");
        const auto result = decodeBoardPanelCapture(text);
        if (i < 4) {
            publication(result, i + 1, "published", RowCount);
            matchesReport(result, oracle.items[i], inputs.at("refresh"));
            originalRows += static_cast<unsigned>(RowCount);
        } else {
            publication(result, 3, "retained", 7);
            matchesReport(result, oracle.items[1], inputs.at("previous"));
        }
        ++publicAccepted;
        const auto edit = simulateBoardPanelEdit(text, {{"TCL", "32"}});
        expect(edit.error && edit.fields.empty() && edit.panelTextEdits.empty(), "Public route allowed an editor");
        ++publicRejected;
    }
    const auto sample = fixture(0);
    const std::pair<std::string, std::string> substitutions[] = {
        {"32902", "4130"}, {"\"z790\"", "\"w890\""}, {"\"linux-1506\"", "\"windows-1506\""},
        {"\"0x011426ba\"", "NaN"}, {"\"0x011426ba\"", "null"},
        {"\"label\": \"TCL\"", "\"label\": \"TCL\", \"label\": \"TCL\""}
    };
    for (const auto &entry : substitutions) {
        auto bad = sample;
        const auto at = bad.find(entry.first);
        expect(at != std::string::npos, "Public rejection test did not modify the fixture");
        bad.replace(at, entry.first.size(), entry.second);
        const auto result = decodeBoardPanelCapture(bad);
        expect(result.error && result.fields.empty() && result.panelTextEdits.empty(), "Public rejection leaked rows");
        ++publicRejected;
    }
}

using Inputs = std::array<Json, 4>;
void incompletePages(const Inputs &captures, const Json &oracle) {
    for (unsigned now = 0; now < captures.size(); ++now) {
        for (std::size_t prefix = 0; prefix <= RowCount; ++prefix) {
            auto inputs = captures[now];
            inputs.members.at("refresh").members.at("rows").items.resize(prefix);
            if (prefix < RowCount) {
                const auto empty = decode(inputs);
                publication(empty, now + 1, "pending", prefix);
                expect(empty.fields.size() == 2, "Published partial rows without a previous report");
                ++emptyPages;
            }
            for (unsigned last = 0; last < captures.size(); ++last) {
                inputs.members["previous"] = captures[last].at("refresh");
                const auto result = decode(inputs);
                if (prefix < RowCount) {
                    publication(result, now + 1, "retained", prefix);
                    matchesReport(result, oracle.items[last], inputs.at("previous"));
                    ++retainedPages;
                } else {
                    publication(result, now + 1, "published", prefix);
                    matchesReport(result, oracle.items[now], inputs.at("refresh"));
                    ++replacements;
                }
            }
        }
    }
}

std::string hexWord(std::uint32_t n) {
    std::ostringstream out;
    out << "0x" << std::hex << std::setw(8) << std::setfill('0') << n;
    return out.str();
}

void payloadBits(const Inputs &captures, const Json &layouts) {
    std::vector<std::uint32_t> patterns{0, UINT32_MAX};
    for (unsigned bit = 0; bit < 32; ++bit) {
        const auto mask = UINT32_C(1) << bit;
        patterns.push_back(mask);
        patterns.push_back(~mask);
    }
    for (unsigned t = 0; t < captures.size(); ++t) {
        const auto &transactions = layouts.items.at(t).at("transactions").items;
        expect(transactions.size() == RowCount, "Original layout length differs");
        auto inputs = captures[t];
        for (const auto word : patterns) {
            const auto hex = hexWord(word);
            for (auto &row : inputs.members.at("refresh").members.at("rows").items)
                row.members.at("ready_low").text = hex;
            const auto result = decode(inputs);
            publication(result, t + 1, "published", RowCount);
            for (std::size_t i = 0; i < transactions.size(); ++i) {
                const auto &tx = transactions[i];
                const auto low = capture_json::uint(tx.at("low"), 31);
                const auto high = capture_json::uint(tx.at("high"), 31);
                expect(high >= low && high - low < 31, "Unexpected original field width");
                const unsigned mask = (1u << (high - low + 1)) - 1u;
                const unsigned bias = tx.at("field").text == "CMD Rate" ? 1u : 0u;
                expect(result.fields.at(i + 3).raw == hex &&
                       result.fields.at(i + 3).display == std::to_string(((word >> low) & mask) + bias),
                       "A timing payload bit or display bias differs");
                ++syntheticRows;
            }
        }
    }
}

void invalidInputs(const Inputs &captures) {
    for (const auto &sample : captures) {
        for (std::size_t i = 0; i < RowCount; ++i) {
            auto bad = sample;
            auto &rows = bad.members.at("refresh").members.at("rows").items;
            rows[i].members.at("label") = rows[(i + 1) % RowCount].at("label");
            reject(bad);
        }
    }
    for (const auto *target : {"0", "5", "-1", "2.5", "true", "\"1\"", "null"}) {
        auto bad = captures[0];
        bad.members.at("refresh").members.at("target") = parse(target);
        reject(bad);
    }
    for (const auto *word : {"null", "true", "4294967295", "1.5", "\"\"", "\"nan\"", "\"0x100000000\"",
                             "\"0x0000000z\"", "\"0X01234567\"", "\"0x01\""}) {
        auto bad = captures[0];
        bad.members.at("refresh").members.at("rows").items.back().members.at("ready_low") = parse(word);
        reject(bad);
    }
    for (const auto *edition : {"windows-1506", "linux", ""}) {
        auto bad = captures[0];
        bad.members.at("source_build").text = edition;
        reject(bad);
    }
    for (const auto *value : {"null", "{}", "false", "\"rows\""}) {
        auto bad = captures[0];
        bad.members.at("refresh").members.at("rows") = parse(value);
        reject(bad);
    }
    auto bad = captures[0];
    auto &rows = bad.members.at("refresh").members.at("rows").items;
    rows.push_back(rows.front());
    reject(bad);
    bad = captures[0];
    bad.members.at("refresh").members.at("target") = parse("2");
    reject(bad); // The captured RTL labels still name target 1.
    bad = captures[0];
    bad.members["previous"] = bad.at("refresh");
    bad.members.at("previous").members.at("rows").items.pop_back();
    reject(bad);
    bad = captures[0];
    bad.members["previous"] = parse("null");
    reject(bad);
    bad = captures[0];
    bad.members["editor"] = parse("1");
    reject(bad);
    bad = captures[0];
    bad.members.at("refresh").members["descriptor"] = parse("1");
    reject(bad);
    bad = captures[0];
    bad.members.at("refresh").members.at("rows").items.front().members["value"] = parse("0");
    reject(bad);
    bad = captures[0];
    bad.members.at("refresh").members.at("rows").items.front().members.erase("ready_low");
    reject(bad);
    const std::map<std::string, std::string> edits{{"TCL", "32"}};
    reject(captures[0], &edits);
}
}

int main() {
    try {
        const auto oracle = parse(fileText("docs/validation/r7-z790-c-rea.json")).at("pages");
        expect(oracle.items.size() == 4, "Expected four original reports");
        Inputs captures;
        for (unsigned i = 0; i < captures.size(); ++i) captures[i] = parse(fixture(i)).at("inputs");
        publicExamples(oracle);
        incompletePages(captures, oracle);
        const auto evidence = fileText("docs/validation/r6-z790-a-rea.json");
        const auto layouts = capture_json::Parser(evidence, 1048576, 65536).parse().at("mailbox_layouts");
        payloadBits(captures, layouts);
        invalidInputs(captures);
        std::cout << "public_accepted=" << publicAccepted << " public_rejected=" << publicRejected
                  << " direct_accepted=" << directAccepted << " direct_rejected=" << directRejected
                  << " original_rows=" << originalRows << " pending=" << emptyPages
                  << " retained=" << retainedPages << " replaced=" << replacements
                  << " synthetic_bit_rows=" << syntheticRows << '\n';
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
