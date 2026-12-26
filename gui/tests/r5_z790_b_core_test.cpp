// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r5_z790_b.h"
#include <cassert>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>

using namespace octool::core;
using capture_json::Json;
namespace {
const char route[] = R"("pci_device":42752,"hedt_bdf":-1)";
unsigned validCases = 0, rejectedCases = 0;

BoardPanelResult run(const std::string &action, const Json &input,
                     const std::map<std::string, std::string> *edits = nullptr, std::uint16_t vendor = 0x8086) {
    BoardPanelResult result;
    result.board = "z790";
    result.action = action;
    result.pciVendor = vendor;
    decodeR5Z790B(input, result, edits);
    return result;
}

const BoardPanelField *field(const BoardPanelResult &result, const std::string &control) {
    for (const auto &item : result.fields) if (item.control == control) return &item;
    return nullptr;
}
const BoardPanelField &get(const BoardPanelResult &result, const std::string &control) {
    const auto *item = field(result, control);
    assert(item);
    return *item;
}
std::string hex64(std::uint64_t raw) {
    std::ostringstream out;
    out << "0x" << std::hex << std::setw(16) << std::setfill('0') << raw;
    return out.str();
}
std::string sample(std::uint64_t raw) { return "\"" + hex64(raw) + "\""; }
Json parse(const std::string &s) { return capture_json::Parser(s).parse(); }
Json writeInputs(unsigned row, const std::string &text, const std::string &reads,
                 const std::string &accepts = "[]") {
    return parse("{" + std::string(route) + ",\"combo_index\":" + std::to_string(row) +
                 ",\"edit\":\"" + text + "\",\"reads\":[" + reads + "],\"set_accepts\":" + accepts + "}");
}
Json reportInputs(const std::string &reads, bool ok, bool rkl) {
    return parse("{" + std::string(route) + ",\"reads\":[" + reads + "],\"wrapper_ok\":" +
                 (ok ? "true" : "false") + ",\"rocket_lake\":" + (rkl ? "true" : "false") + "}");
}

void bitEdits() {
    for (unsigned row : {17u, 18u}) for (unsigned bit = 0; bit < 32; ++bit) for (unsigned value : {0u, 1u}) {
        const std::uint32_t initial = UINT32_C(1) << bit;
        const std::uint32_t last = ~initial;
        const auto first = sample(0) + "," + sample(UINT64_C(0x800000fe00000000) | initial) + ",";
        const auto second = sample(UINT64_C(0x340000ffff)) + "," + sample(last);
        const auto input = writeInputs(row, std::to_string(value), (row == 17 ? first : "") + second,
                                       row == 17 ? "[false,true]" : "[false]");
        const auto result = run("tvb-write", input);
        const auto updated = (last & ~UINT32_C(16)) | (value << 4);
        assert(get(result, "bit4_set").raw == hex64(UINT64_C(0x8000001900000000) | updated));
        assert(get(result, "bit4_set").display == (row == 17 ? "accepted" : "rejected"));
        if (row == 17) {
            const auto mask = (initial & ~UINT32_C(8)) | (value << 3);
            assert(get(result, "bit3_set").raw == hex64(UINT64_C(0x8000001900000000) | mask));
            assert(get(result, "bit3_set").display == "rejected");
        } else assert(!field(result, "bit3_set") && !field(result, "bit3_get"));
        assert(get(result, "notice").display == "Applied!" && !field(result, "report_word"));
        ++validCases;
    }
}

void editStrings() {
    const std::pair<const char *, const char *> cases[] = {
        {"", nullptr}, {"0", "0"}, {"2", "2"}, {"+01", "1"}, {"  ", "0"}, {"-1", "0"},
        {"1x", "0"}, {"\\u22121", "0"}, {"\\u00a01\\u3000", "1"}, {"4294967295", "4294967295"},
        {"4294967296", "0"}
    };
    for (unsigned row : {17u, 18u}) for (const auto &pair : cases) {
        const auto one = sample(3) + "," + sample(UINT32_C(0xff));
        const auto input = writeInputs(row, pair.first, !pair.second ? "" : row == 17 ? one + "," + one : one);
        const auto result = run("tvb-write", input);
        if (pair.second) {
            assert(get(result, "converted_uint").raw == pair.second);
            assert(get(result, "notice").display == "Applied!");
        } else {
            assert(!field(result, "converted_uint") && !field(result, "bit4_get"));
            assert(get(result, "notice").display == "Nothing to Write!");
        }
        assert(result.panelTextEdits.size() == 1 && result.panelTextEdits.front().control == "lineEdit_2");
        ++validCases;
    }
    const auto input = writeInputs(18, "1", sample(0) + "," + sample(16));
    for (const std::string &text : {std::string{}, std::string("bad"), std::string("2")}) {
        const std::map<std::string, std::string> edits{{"lineEdit_2", text}};
        const auto result = run("tvb-write", input, &edits);
        assert(get(result, "lineEdit_2").raw == text);
        if (text.empty()) assert(!field(result, "bit4_get") && get(result, "notice").raw == "Error");
        else assert(get(result, "bit4_set").raw == hex64(UINT64_C(0x8000001900000000) | (text == "2" ? 16u : 0u)));
        ++validCases;
    }
}

void cutoffs() {
    for (unsigned row : {17u, 18u}) for (unsigned count : {0u, 1u, 99u, 100u, 101u, 111u}) {
        std::string prefix;
        for (unsigned i = 0; i < count; ++i) prefix += (i == 0 ? "" : ",") + sample(UINT64_C(1) << 63);
        const auto key = row == 17 ? "bit3." : "bit4.";
        const auto busyResult = run("tvb-write", writeInputs(row, "1", prefix));
        assert(get(busyResult, "awaiting").raw == std::string(key) + "poll" && !field(busyResult, "notice"));
        prefix += (count == 0 ? "" : ",") + sample(42);
        const auto ready = run("tvb-write", writeInputs(row, "1", prefix));
        assert(get(ready, "awaiting").raw == std::string(key) + "operand" && !field(ready, "notice"));
        validCases += 2;
    }
    const auto partial = run("tvb-write", writeInputs(17, "1", sample(42) + ",null," + sample(1)));
    assert(get(partial, "bit3_operand").display == "outputs retained" && get(partial, "bit3_set").raw == hex64(UINT64_C(0x800000190000002a)));
    assert(get(partial, "awaiting").raw == "bit4.operand" && !field(partial, "notice"));
    const auto untouched = run("tvb-write", writeInputs(18, "1", "null,null"));
    assert(get(untouched, "bit4_poll_2").raw == hex64(UINT64_C(0x8000001800000000)));
    assert(get(untouched, "awaiting").raw == "bit4.poll");
    validCases += 2;
}

void reports() {
    const std::uint64_t status[] = {0, UINT64_C(0x8000000000000000), UINT64_C(0xfe00000000), UINT64_C(0x800000fe00000000)};
    for (unsigned mask = 0; mask < 16; ++mask) for (const auto high : status)
        for (bool ok : {false, true}) for (bool rkl : {false, true}) {
            const auto result = run("tvb-report", reportInputs(sample(high | (mask << 1)), ok, rkl));
            assert(get(result, "report_word").display == (!high && ok ? "ready" : "unconfirmed"));
            assert(get(result, "report_delay_us").raw == "1000" && !field(result, "notice"));
            for (unsigned bit = 1; bit <= (rkl ? 3u : 4u); ++bit)
                assert(get(result, "report_bit" + std::to_string(bit)).raw == std::to_string((mask >> (bit - 1)) & 1u));
            if (rkl) assert(!field(result, "report_bit4"));
            else assert(get(result, "report_bit4").label == "TVB VMax Sress Disabled");
            ++validCases;
        }
    const auto missing = run("tvb-report", reportInputs("", false, false));
    assert(get(missing, "awaiting").raw == "report.read" && !field(missing, "report_bit1"));
    const auto retained = run("tvb-report", reportInputs("null", false, false));
    assert(get(retained, "report_word").raw == "outputs retained" && get(retained, "report_bit4").raw == "0");
    validCases += 2;
}

void reject(const std::string &action, const Json &input, const std::map<std::string, std::string> *overrides = nullptr,
            std::uint16_t vendor = 0x8086) {
    try { run(action, input, overrides, vendor); }
    catch (const std::invalid_argument &) { ++rejectedCases; return; }
    assert(false);
}
void invalid() {
    const auto good = writeInputs(18, "1", sample(0) + "," + sample(2));
    for (const auto &entry : std::map<std::string, std::string>{{"pci_device", "42881"}, {"hedt_bdf", "0"},
             {"reads", "false"}, {"wrapper_ok", "1"}, {"edit", "true"}, {"rocket_lake", "false"},
             {"set_accepts", "[1]"}, {"combo_index", "16"}}) {
        auto bad = good;
        bad.members[entry.first] = parse(entry.second);
        reject("tvb-write", bad);
    }
    const std::map<std::string, std::string> wrong{{"lineEdit_1", "1"}};
    reject("tvb-write", good, &wrong);
    reject("tvb-write", good, nullptr, 0x1022);
    reject("tvb-write", writeInputs(18, "", sample(0)));
    reject("tvb-write", writeInputs(18, "0", sample(0), "[false]"));
    reject("tvb-write", writeInputs(18, "0", sample(0) + "," + sample(0), "[true,false]"));
    reject("tvb-write", writeInputs(18, "0", sample(0) + "," + sample(0) + "," + sample(0)));
    reject("tvb-write", writeInputs(18, "0", "\"0x12\""));
    reject("tvb-report", good);
    reject("tvb-report", reportInputs("null,null", false, false));
    reject("tvb-report", reportInputs("null", false, false), &wrong);
    reject("tvb-other", good);
}

// Optional comparison against the separately archived original-instruction executions.
// The product commit's default CTest is independent of the validation archive.
void compareOriginal(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    assert(file);
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    const auto data = capture_json::Parser(text, 1048576, 65536).parse();
    unsigned writes = 0, samples = 0;
    for (const auto &test : data.at("cases").items) {
        auto input = writeInputs(18, "", "");
        input.members["combo_index"] = test.at("index");
        input.members["edit"] = test.at("edit");
        input.members["reads"] = test.at("input_reads");
        input.members["wrapper_ok"] = test.at("wrapper_ok");
        for (const auto &op : test.at("writes").items)
            if (op.at("command").text == "SET") input.members["set_accepts"].items.push_back(op.at("simulated_set_accepted"));
        const auto result = run("tvb-write", input);
        const auto &number = test.at("converted_uint");
        if (number.kind != Json::Null) assert(get(result, "converted_uint").raw == number.text);
        unsigned bit = test.at("index").text == "17" ? 3u : 4u;
        unsigned polls[5]{};
        for (const auto &read : test.at("reads").items) {
            const auto n = capture_json::uint(read.at("bit"), 4);
            const auto key = "bit" + std::to_string(n) + (read.at("read").text == "poll"
                ? "_poll_" + std::to_string(++polls[n]) : "_operand");
            assert(get(result, key).raw == read.at("outputs").text);
        }
        for (const auto &op : test.at("writes").items) {
            const bool set = op.at("command").text == "SET";
            const std::string key = "bit" + std::to_string(bit) + (set ? "_set" : "_get");
            const auto &actual = get(result, key);
            assert(actual.raw == op.at("word").text);
            if (set) {
                assert(actual.display == (op.at("simulated_set_accepted").text == "true" ? "accepted" : "rejected"));
                ++bit;
            }
        }
        const auto &wait = test.at("awaiting");
        if (wait.kind == Json::Null) assert(!field(result, "awaiting"));
        else assert(get(result, "awaiting").raw == "bit" + wait.at("bit").text + "." + wait.at("read").text);
        const auto &dialog = test.at("dialog");
        if (dialog.kind == Json::Null) assert(!field(result, "notice"));
        else assert(get(result, "notice").raw == dialog.items.at(1).text && get(result, "notice").display == dialog.items.at(2).text);
        ++writes;
    }
    for (const auto &test : data.at("independent_report_cases").items) {
        auto input = reportInputs("", test.at("wrapper_ok").text == "true", test.at("isit_rkl_result").text == "true");
        if (test.at("read_capture_missing").text == "false") input.members["reads"].items.push_back(test.at("word"));
        const auto result = run("tvb-report", input);
        unsigned bit = 1;
        for (const auto &row : test.at("rows").items) {
            const std::string key = "report_bit" + std::to_string(bit++);
            const auto &actual = get(result, key);
            assert(actual.label == row.items.at(0).text && actual.raw == (row.items.at(1).text == "true" ? "1" : "0"));
        }
        assert(!field(result, "report_bit" + std::to_string(bit)));
        ++samples;
    }
    assert(writes == 120 && samples == 35);
    std::cout << writes << " original Write slots and " << samples << " independent report samples matched\n";
}
} // namespace

int main(int argc, char **argv) {
    bitEdits();
    editStrings();
    cutoffs();
    reports();
    invalid();
    std::cout << validCases << " valid TVB captures and " << rejectedCases << " rejected captures passed\n";
    if (argc == 2) compareOriginal(argv[1]);
    return 0;
}
