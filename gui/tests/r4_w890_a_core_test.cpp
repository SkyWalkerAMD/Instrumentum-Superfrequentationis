// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r4_w890_a.h"
#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace octool::core;
using capture_json::Json;

namespace {
std::string fixture(const char *name) {
    const std::string source = __FILE__;
    const std::string dir = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream in(dir + "../../analysis/fixtures/board-w890-vrm-mc-" + name + ".json",
                     std::ios::binary);
    assert(in.is_open());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void checkFields(const BoardPanelResult &result, const std::array<const char *, 14> &raw,
                 const std::array<const char *, 14> &display) {
    assert(!result.error && result.panel == "w890_vrm_module" && result.fields.size() == 14);
    const char *labels[] = {"IOut Scale", "Temp Scale", "DVID Slew Up", "DVID Slew Down",
                            "VMin", "VMax", "Gamer LL Override MOhms"};
    for (unsigned i = 0; i < result.fields.size(); ++i) {
        const unsigned page = i / 7, slot = i % 7;
        const auto &field = result.fields[i];
        const std::string control = slot < 4 ? "comboBox_" + std::to_string(17 + page * 4 + slot)
                                             : "lineEdit_" + std::to_string(13 + page * 3 + slot - 4);
        assert(field.visible && field.control == control);
        assert(field.label == "MC_VDD" + std::to_string(page) + " / " + labels[slot]);
        assert(field.raw == raw[i] && field.display == display[i]);
    }
}

BoardPanelResult simulate(const Json &inputs) {
    BoardPanelResult result;
    try {
        decodeW890McRefresh(inputs, result);
    } catch (const std::invalid_argument &ex) {
        result.error = 1;
        result.detail = ex.what();
        assert(result.fields.empty()); // Even a failure on the last page precedes the first setter.
    }
    return result;
}

unsigned matrixCases(const Json &good) {
    unsigned cases = 0;
    // Every pair of row lengths through the two precise five/six-element minima.
    // The widget reads indices 0, 1, 3, 4 alternately, and then MC_VDD1 index 5.
    for (unsigned first = 0; first <= 6; ++first) {
        for (unsigned second = 0; second <= 6; ++second) {
            auto input = good;
            auto &rows = input.members.at("gamer_values").items;
            rows[0].items.resize(first);
            rows[1].items.resize(second);
            std::string expected;
            for (unsigned slot : {0u, 1u, 3u, 4u, 5u}) {
                if (slot < 5 && first <= slot)
                    expected = "row 0 is missing index " + std::to_string(slot);
                else if (second <= slot)
                    expected = "row 1 is missing index " + std::to_string(slot);
                if (!expected.empty()) break;
            }
            const auto result = simulate(input);
            if (expected.empty()) assert(!result.error && result.fields.size() == 14);
            else assert(result.error && result.detail == "return_gamer_values_both " + expected);
            ++cases;
        }
    }
    for (unsigned count = 0; count < 2; ++count) {
        auto input = good;
        input.members.at("gamer_values").items.resize(count);
        const auto result = simulate(input);
        assert(result.error && result.detail == "return_gamer_values_both is missing row " + std::to_string(count));
        ++cases;
    }
    return cases;
}

unsigned selectorCases(const Json &good, const Json &trace) {
    unsigned cases = 0;
    for (unsigned selector : {0x78cu, 0x78du, 0x78eu, 0x790u}) {
        auto other = good;
        other.members.at("selector").text = std::to_string(selector);
        assert(simulate(other).error);
        ++cases;
    }
    auto untagged = good;
    untagged.members.erase("selector");
    assert(simulate(untagged).error);
    auto mixed = good;
    mixed.members["ec_trace"] = trace.at("ec_trace");
    assert(simulate(mixed).error);
    return cases + 2;
}

unsigned dvidCases(const Json &good) {
    auto input = good;
    auto &rows = input.members.at("gamer_values").items;
    rows[0].items[5].text = "255"; // MC_VDD0 ignores its actual DVID word.
    auto r = simulate(input);
    assert(!r.error && r.fields[2].raw == "4" && r.fields[3].raw == "3");
    rows[0].items[4].text = "18";
    r = simulate(input);
    assert(!r.error && r.fields[1].raw == "18" && r.fields[2].raw == "2" && r.fields[3].raw == "1");
    rows[1].items[4].text = "34";
    r = simulate(input);
    assert(!r.error && r.fields[8].raw == "34" && r.fields[9].raw == "6" && r.fields[10].raw == "11");
    rows[1].items[5].text = "241";
    r = simulate(input);
    assert(!r.error && r.fields[9].raw == "1" && r.fields[10].raw == "15");
    assert(r.fields[2].raw == "2" && r.fields[3].raw == "1");
    return 4;
}

std::vector<Json> &transactions(Json &input) {
    return input.members.at("ec_trace").members.at("transactions").items;
}

unsigned ecCases(const Json &good) {
    unsigned cases = 0, blockReads = 0;
    const auto &original = good.at("ec_trace").at("transactions").items;
    assert(original.size() == 24);
    for (unsigned i = 0; i < original.size(); ++i) {
        auto truncated = good;
        transactions(truncated).resize(i);
        assert(simulate(truncated).error);
        ++cases;
        if (original[i].at("op").text != "read-block") continue;
        ++blockReads;
        for (unsigned length = 0; length < 4; ++length) {
            auto shortRead = good;
            auto &sequence = transactions(shortRead);
            sequence.resize(i + 1); // The native range error also skips the final EC gate.
            sequence[i].members.at("bytes").items.resize(length);
            const auto result = simulate(shortRead);
            assert(result.error && result.detail == "VRM EC read-block is missing index 3");
            ++cases;
        }
    }
    assert(blockReads == 8);
    // Exchange each pair of adjacent requests to check the complete sequence.
    for (unsigned i = 1; i < original.size(); ++i) {
        auto reordered = good;
        auto &seq = transactions(reordered);
        std::swap(seq[i - 1], seq[i]);
        assert(simulate(reordered).error);
        ++cases;
    }
    for (unsigned other : {0xa0u, 0xa4u, 0xa8u, 0xbcu}) {
        auto wrong = good;
        for (auto &record : transactions(wrong))
            if (record.has("address")) record.members.at("address").text = std::to_string(other);
        assert(simulate(wrong).error);
        ++cases;
    }
    auto trailing = good;
    transactions(trailing).push_back(original.front());
    assert(simulate(trailing).error);
    return cases + 1;
}
}

int main() {
    const auto vectorJson = fixture("refresh"), ecJson = fixture("ec-refresh");
    checkFields(decodeBoardPanelCapture(vectorJson),
                {{"2","52","4","3","11.9","22.7","1.25","1","1","6","11","31.9","42.7","2.5"}},
                {{"50%","","12.5mV/uS","0.75 of Up","11","22","1.25",
                  "75%","50%","17.5mV/uS","2.75 of Up","31","42","2.5"}});
    checkFields(decodeBoardPanelCapture(ecJson),
                {{"2","34","2","2","72","128","288","3","1","7","12","64","90","1024"}},
                {{"50%","","7.5mV/uS","0.5 of Up","281","500","5.625",
                  "25%","50%","20mV/uS","3 of Up","500","703","19.98"}});
    const auto matrix = capture_json::Parser(vectorJson, BoardPanelCaptureMaxBytes).parse().at("inputs");
    const auto trace = capture_json::Parser(ecJson, BoardPanelCaptureMaxBytes).parse().at("inputs");
    std::cout << "MC refresh fixtures=2 matrix_shapes=" << matrixCases(matrix)
              << " selectors=" << selectorCases(matrix, trace) << " dvid=" << dvidCases(matrix)
              << " ec_boundaries=" << ecCases(trace) << '\n';
}
