// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_w890_b.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {
using namespace octool::core;
using capture_json::Json;

const std::array<const char *, 5> controls{{"label_14", "label_13", "label_16", "label_20", "label_22"}};
const std::array<const char *, 5> captions{{"PCH_V105", "PCH_V082", "VNN Main", "CPU 3.3V", "PCH_V18A"}};
const std::array<std::size_t, 5> publication{{1, 0, 2, 3, 4}};
unsigned cases = 0, rejects = 0;

Json parse(const std::string &text) { return capture_json::Parser(text).parse(); }
Json number(unsigned n) { return parse(std::to_string(n)); }

Json document(const std::string &name) {
    const std::string ownPath = __FILE__;
    std::ifstream file(ownPath.substr(0, ownPath.find_last_of("/\\") + 1) + "../../" + name, std::ios::binary);
    assert(file.is_open());
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    // The original replay report includes both executables and exceeds a product capture's byte limit.
    return capture_json::Parser(text, 256 * 1024, 32768).parse();
}

BoardPanelResult run(const Json &input, const std::string &action = "board-ec-rails-refresh",
                     const std::map<std::string, std::string> *edits = nullptr) {
    ++cases;
    BoardPanelResult result;
    result.action = action;
    decodeR7W890B(input, result, edits);
    assert(result.panel == "w890_mb" && result.panelTextEdits.empty());
    return result;
}

const BoardPanelField &field(const BoardPanelResult &result, const std::string &name) {
    const auto it = std::find_if(result.fields.begin(), result.fields.end(),
                                 [&](const BoardPanelField &row) { return row.control == name; });
    assert(it != result.fields.end());
    return *it;
}

std::string join(const Json &values) {
    std::string text;
    for (const auto &value : values.items) {
        if (!text.empty()) text += ' ';
        text += value.text;
    }
    return text;
}

void compareOriginal(const BoardPanelResult &result, const Json &seen, bool windows) {
    const auto &returned = seen.at("returned").items;
    const auto &transactions = seen.at("transactions").items;
    assert(field(result, "outcome").raw == seen.at("boundary").text);
    assert(field(result, "ec_byte_returns").raw == std::to_string(returned.size()));
    assert(field(result, "staged").raw == join(seen.at("returned")));
    assert(field(result, "staged").display == join(seen.at("staged")));
    assert(field(result, "vrm_getter_calls").raw == seen.at("getter_calls").text);
    assert(field(result, "vrm_getter_returns").raw == seen.at("getter_returns").text);
    assert(field(result, "qt_setters").raw == seen.at("qt_setters").text);
    assert(field(result, "selector_writes").raw == std::to_string(windows ? transactions.size() : 0));
    for (std::size_t p = 0; p < publication.size(); ++p) {
        const auto i = publication[p];
        const auto &label = result.fields.at(p);
        assert(label.control == controls[i] && label.label == captions[i] && label.visible);
        assert(label.display == seen.at("display_in_read_order").items.at(i).text);
        const auto &setters = seen.at("rail_setters").items;
        if (p < setters.size()) {
            assert(setters[p].text == label.control && label.raw == returned.at(i).text);
        } else assert(label.raw.empty());
    }
    for (std::size_t i = 0; i < transactions.size(); ++i) {
        const auto &tx = transactions[i];
        const std::string counts = "launches=" + tx.at("launches").text + " polls=" + tx.at("polls").text +
                                   " delays=" + tx.at("delays").text;
        assert(field(result, std::string(controls[i]) + "_poll").raw == counts);
    }
}

Json withBytes(Json input, const Json &bytes) {
    for (std::size_t i = 0; i < controls.size(); ++i)
        input.members.at("reads").items.at(i).members.at("data_reg4") = bytes.items.at(i);
    return input;
}

void originalCases(Json input, const Json &report, bool windows) {
    input.members.at("source_build").text = windows ? "windows-1506" : "linux-1506";
    const auto &original = report.at("source").at(windows ? "windows" : "elf");
    const auto &corpus = report.at("named_input_corpus").items;
    const auto &seen = original.at("named_cases").items;
    assert(corpus.size() == 26 && corpus.size() == seen.size());
    for (std::size_t n = 0; n < corpus.size(); ++n) {
        const auto &sample = corpus[n];
        const auto &name = sample.at("name").text;
        assert(name == seen[n].at("case").text);
        auto test = withBytes(input, sample.at("bytes"));
        auto &rows = test.members.at("reads").items;
        for (std::size_t i = 0; i < rows.size(); ++i)
            rows[i].members.at("status") = sample.at("statuses").items.at(i);
        if (name.find("observation-ended-at-status-") == 0 || name.find("observation-ended-at-data-") == 0) {
            assert(name.back() >= '1' && name.back() <= '5');
            rows.resize(static_cast<std::size_t>(name.back() - '0'));
            rows.back().members.at("data_reg4") = Json{};
        }
        if (sample.has("cut_getter"))
            test.members["before_vrm_return"] = number(1 + capture_json::uint(sample.at("cut_getter"), 13));
        if (sample.has("cut_before_setter")) test.members["after_qt_setters"] = sample.at("cut_before_setter");
        compareOriginal(run(test), seen[n].at("observed"), windows);
    }
    const auto &chain = original.at("chained_refreshes");
    const auto first = run(withBytes(input, parse("[131,145,33,161,66]")));
    compareOriginal(first, chain.at("prior"), windows);
    auto next = withBytes(input, parse("[0,128,255,0,1]"));
    for (auto id : controls) next.members.at("prior_labels").members.at(id).text = field(first, id).display;
    next.members["after_qt_setters"] = number(16);
    compareOriginal(run(next), chain.at("following"), windows);
}

void domains(Json input, bool windows) {
    input.members.at("source_build").text = windows ? "windows-1506" : "linux-1506";
    const std::array<int, 5> bases{{1050, 820, 1020, 3300, 1800}};
    for (unsigned n = 0; n < 256; ++n) {
        const std::array<unsigned, 5> bytes{{n, (3*n + 1) % 256, 255 - n, (n + 128) % 256, (5*n + 7) % 256}};
        auto &rows = input.members.at("reads").items;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            rows[i].members.at("data_reg4") = number(bytes[i]);
            const unsigned ready = 128 + (11*n + 13*static_cast<unsigned>(i) + 7) % 128;
            rows[i].members.at("status").items[0] = number(ready);
        }
        const auto result = run(input);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const int raw = static_cast<int>(bytes[i]);
            const std::string labelControl = controls[i];
            const auto &label = field(result, labelControl);
            assert(label.raw == std::to_string(raw));
            assert(label.display == std::to_string(bases[i] + 10 * (raw < 128 ? raw : 128 - raw)));
        }
    }
    auto &last = input.members.at("reads").items.back().members.at("status").items;
    for (std::size_t busy = 0; busy <= 51; ++busy) {
        last.assign(busy, number(0x7f));
        last.push_back(number(0x9f));
        if (busy == 50) last.push_back(number(0x81));
        const auto result = run(input);
        assert(field(result, "label_22_poll").raw == std::string(busy == 50 ? "launches=2" : "launches=1") +
               " polls=" + std::to_string(last.size()) + " delays=" + std::to_string(busy));
    }
    last.assign(52, number(1));
    assert(field(run(input), "label_22_poll").display == "Busy limit reached");
    last.clear();
    for (unsigned i = 0; i < 2; ++i) {
        last.insert(last.end(), 50, number(0));
        last.push_back(number(0xff));
    }
    last.push_back(number(0x80));
    const auto retry = run(input);
    assert(field(retry, "label_22_poll").raw == "launches=3 polls=103 delays=100");
    assert(field(retry, "selector_writes").raw == (windows ? "5" : "0"));
}

void boundaries(Json input) {
    for (unsigned n = 1; n <= 14; ++n) {
        input.members["before_vrm_return"] = number(n);
        const auto held = run(input);
        assert(field(held, "vrm_getter_returns").raw == std::to_string(n - 1));
        assert(field(held, "qt_setters").raw == "0");
        for (auto id : controls) assert(field(held, id).display == input.at("prior_labels").at(id).text);
    }
    input.members.erase("before_vrm_return");
    for (unsigned n = 0; n < 19; ++n) {
        input.members["after_qt_setters"] = number(n);
        const auto partial = run(input);
        for (std::size_t i = 0; i < publication.size(); ++i) {
            const auto &label = partial.fields.at(i);
            if (n < 15 + i)
                assert(label.raw.empty() && label.display == input.at("prior_labels").at(controls[publication[i]]).text);
            else assert(!label.raw.empty());
        }
    }
    input.members.erase("after_qt_setters");
    for (std::size_t n = 0; n < controls.size(); ++n) {
        auto prefix = input;
        prefix.members.at("reads").items.resize(n);
        const auto partial = run(prefix);
        assert(field(partial, "ec_byte_returns").raw == std::to_string(n));
        assert(field(partial, "outcome").raw == "capture-ended-before-next-read");
        assert(field(partial, "vrm_getter_calls").raw == "0");
    }
}

void reject(const Json &input, const std::string &action = "board-ec-rails-refresh",
            const std::map<std::string, std::string> *edits = nullptr) {
    try { run(input, action, edits); }
    catch (const std::invalid_argument &) { ++rejects; return; }
    assert(false);
}

void malformed(const Json &base) {
    const auto badInput = [&](const char *key, const char *value) {
        auto input = base; input.members[key] = parse(value); reject(input);
    };
    const auto badRead = [&](const char *key, const char *value) {
        auto input = base; input.members.at("reads").items[0].members[key] = parse(value); reject(input);
    };
    badInput("source_build", "\"unknown\"");
    badInput("prior_labels", "[]"); badInput("reads", "{}"); badInput("extra", "0");
    badInput("before_vrm_return", "0"); badInput("before_vrm_return", "15");
    badInput("after_qt_setters", "19"); badInput("after_qt_setters", "1.5");
    badRead("label", "\"label_13\""); badRead("command", "2"); badRead("address", "36");
    badRead("data_reg4", "-1"); badRead("data_reg4", "256"); badRead("data_reg4", "true");
    badRead("status", "[128,128]"); badRead("status", "[]"); badRead("status", "[1]");
    badRead("status", "[128.5]"); badRead("status", "[256]"); badRead("status", "\"128\"");
    badRead("address_override", "4");
    auto input = base;
    input.members.at("reads").items.push_back(input.at("reads").items.back()); reject(input);
    input = base;
    std::swap(input.members.at("reads").items[0], input.members.at("reads").items[1]); reject(input);
    input = base;
    input.members.at("reads").items[0].members.at("data_reg4") = Json{}; reject(input);
    input.members.at("reads").items.resize(1);
    input.members["after_qt_setters"] = number(1); reject(input);
    input = base;
    input.members["before_vrm_return"] = number(14); input.members["after_qt_setters"] = number(0); reject(input);
    input = base;
    input.members.at("prior_labels").members.at("label_16") = number(5); reject(input);
    input = base;
    input.members.at("prior_labels").members.erase("label_22"); reject(input);
    reject(base, "rails-refresh");
    const std::map<std::string, std::string> edits{{"label_22", "5"}};
    reject(base, "board-ec-rails-refresh", &edits);
}
}

int main() {
    const auto normal = document("analysis/fixtures/r7-w890-b-ec-rails-refresh.json");
    const auto partial = document("analysis/fixtures/r7-w890-b-ec-rails-partial.json");
    const auto report = document("docs/validation/r7-w890-b-rea.json");
    assert(normal.at("action").text == "board-ec-rails-refresh" && partial.at("action").text == normal.at("action").text);
    const auto &base = normal.at("inputs");
    compareOriginal(run(base), report.at("source").at("elf").at("named_cases").items.at(0).at("observed"), false);
    compareOriginal(run(partial.at("inputs")), report.at("source").at("windows").at("chained_refreshes").at("following"), true);
    for (bool windows : {false, true}) {
        originalCases(base, report, windows);
        domains(base, windows);
    }
    boundaries(base);
    malformed(base);
    std::cout << "W890 EC rail refresh: " << cases << " captures, including " << rejects << " expected rejections\n";
}
