// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include <array>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace octool::core;
namespace {
using capture_json::Json;
unsigned independentCases = 0;

std::string quote(const std::string &s) {
    std::string value = "\"";
    for (const char c : s) {
        assert(static_cast<unsigned char>(c) >= 0x20);
        if (c == '\\' || c == '"') value += '\\';
        value += c;
    }
    return value + "\"";
}

std::string capture(const char *action, const std::string &inputs, bool trx50 = false) {
    return std::string(R"({"schema":1,"pci_vendor":4130,"board":)") + quote(trx50 ? "trx50" : "wrx90e") +
           R"(,"dmi_product":)" + quote(trx50 ? "Pro WS TRX50-SAGE WIFI" : "Pro WS WRX90E-SAGE SE") +
           R"(,"action":)" + quote(action) + R"(,"inputs":)" + inputs + "}";
}

std::string inputs(const std::string &replies, const std::string &extra = {},
                   const std::string &clk1 = "old CLK1", const std::string &clk0 = "old CLK0") {
    return std::string(R"({"original_os":"windows","responds_at_d2":false,"edits":{"d1_5":)") +
           quote(clk1) + R"(,"d1_6":)" + quote(clk0) + R"(},"fch_readback":)" + replies + extra + "}";
}

const BoardPanelField *find(const BoardPanelResult &r, const std::string &key) {
    for (const auto &f : r.fields) if (f.control == key) return &f;
    return nullptr;
}

const BoardPanelField &field(const BoardPanelResult &r, const std::string &key) {
    const auto *f = find(r, key);
    assert(f);
    return *f;
}

BoardPanelResult run(const char *action, const std::string &in, bool trx50 = false) {
    ++independentCases;
    return decodeBoardPanelCapture(capture(action, in, trx50));
}

// Positive 1/16 MHz steps. A two-digit whole part retains four decimals;
// a three-digit whole part rounds its fourth decimal half-up at Qt's g/6.
std::string expectedText(unsigned whole, unsigned sixteenths) {
    const unsigned scale = whole < 100 ? 10000u : 1000u;
    const unsigned decimal = (sixteenths * scale + 8u) / 16u;
    if (!decimal) return std::to_string(whole);
    std::string digits = std::to_string(scale + decimal).substr(1);
    while (digits.back() == '0') digits.pop_back();
    return std::to_string(whole) + "." + digits;
}

void writeLittleEndian(std::ostream &out, std::uint64_t word, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i) {
        const auto byte = static_cast<unsigned char>((word >> (i * 8u)) & 0xffu);
        out.write(reinterpret_cast<const char *>(&byte), 1);
    }
}

void allPairs(std::ostream *matrix) {
    const std::array<unsigned, 56> table{{
        100,101,102,103,96,97,98,99,108,109,110,111,104,105,106,107,
        116,117,118,119,112,113,114,115,124,125,126,127,120,121,122,123,
        132,133,134,135,128,129,130,131,140,141,142,143,136,137,138,139,
        148,149,150,151,144,145,146,147
    }};
    for (unsigned index = 0; index < 512; ++index) {
        for (unsigned fraction = 0; fraction < 16; ++fraction) {
            const auto first = (0xb5ac5a67u & ~0x1ff0u) | (index << 4);
            const auto second = (0x0fab96f3u & ~(15u << 25)) | (fraction << 25);
            const auto replies = R"([{"status":)" + std::to_string(index & 1u) + R"(,"word":)" +
                std::to_string(first) + R"(},{"status":)" + std::to_string((index & 1u) ^ 1u) +
                R"(,"word":)" + std::to_string(second) + "}]";
            const auto r = run("mb2-apply-bclk", inputs(replies));
            const auto whole = index < table.size() ? table[index] : 151u;
            assert(!r.error && r.panel == "tr5_mb2" && r.panelTextEdits.size() == 1);
            assert(field(r, "fch_read_index").display == std::to_string(index));
            assert(field(r, "fch_read_fraction").display == std::to_string(fraction));
            assert(field(r, "d1_5").display == expectedText(whole, fraction));
            const double actual = std::stod(field(r, "clk1_readback").raw);
            assert(actual == whole + fraction / 16.0);
            assert(field(r, "d1_6").display == "old CLK0" && !field(r, "d1_6").visible);
            if (matrix) {
                std::uint64_t bits = 0;
                static_assert(sizeof(bits) == sizeof(actual), "Expected an eight-byte double");
                std::memcpy(&bits, &actual, sizeof(actual));
                writeLittleEndian(*matrix, first, 4);
                writeLittleEndian(*matrix, second, 4);
                writeLittleEndian(*matrix, bits, 8);
            }
        }
    }
}

void routesAndStops() {
    const std::string returned = R"([{"status":"0xffffffff"},{"status":"0x80000000","word":"0x1e000000"}])";
    for (bool trx50 : {false, true}) {
        for (unsigned gate : {0u, 1u, 2u, 128u, 255u}) {
            const auto r = run("mb2-bclk-refresh", inputs(returned, R"(,"refresh_clock_gate":)" +
                std::to_string(gate) + R"(,"refresh_tail_reached":true)"), trx50);
            assert(!r.error && r.panelTextEdits.empty() && !find(r, "clk1_setter"));
            assert(field(r, "d1_5").display == (gate ? "100.938" : "old CLK1"));
            assert((find(r, "fch_read_index") != nullptr) == (gate != 0));
            assert(field(r, "refresh_clock_gate_after").display == "0");
        }
        for (unsigned stop : {0u, 1u}) for (bool apply : {false, true}) {
            const auto r = run(apply ? "mb2-apply-bclk" : "mb2-bclk-refresh",
                inputs(stop ? R"([{"status":1,"word":0}])" : "[]", apply ? "" : R"(,"refresh_clock_gate":1)"), trx50);
            assert(!r.error && (find(r, "clk1_setter") != nullptr) == apply);
            assert(field(r, stop ? "fch_read_fraction" : "fch_read_index").display == "Awaiting reply");
            assert(!find(r, "clk1_readback") && !find(r, "refresh_clock_gate_after"));
            assert(field(r, "d1_5").display == "old CLK1" && !field(r, "d1_6").visible);
        }
        const auto source = capture("mb2-apply-bclk", inputs(returned), trx50);
        ++independentCases;
        const auto edited = simulateBoardPanelEdit(source, {{"d1_5", "151.875"}});
        assert(!edited.error && field(edited, "clk1_setter").raw == "151.875" &&
               field(edited, "d1_5").display == "100.938");
        ++independentCases;
        assert(simulateBoardPanelEdit(source, {{"d1_6", "100"}}).error);
        const auto legacy = run("mb2-apply-bclk",
            R"({"original_os":"windows","responds_at_d2":false,"edits":{"d1_5":"2"},"clock_replies":{"clk1":147.5}})",
            trx50);
        assert(!legacy.error && field(legacy, "d1_5").display == "147.5" && !find(legacy, "fch_read_index"));
    }
    const char *invalid[] = {
        R"([{"status":-1}])", R"([{"status":"0xff"}])", R"([{"status":4294967296}])",
        R"([{"status":1,"word":-1}])", R"([{"status":0,"word":1.5}])", R"([{"status":0,"extra":1}])",
        R"([{"word":7}])", R"([{"status":0,"word":3,"device":true}])", R"([{"status":0,"device":true}])",
        R"([{"status":0,"device":false}])", "{}", "[{},{},{}]", "[null]"
    };
    for (const auto *bad : invalid) assert(run("mb2-apply-bclk", inputs(bad)).error);
    assert(run("mb2-apply-bclk", inputs(returned, R"(,"clock_replies":{"clk1":100})")).error);
    assert(run("mb2-apply-bclk", inputs(returned, R"(,"refused_mmio_writes":[0])")).error);
    assert(run("mb2-bclk-refresh", inputs(returned, R"(,"refresh_clock_gate":256)")).error);
    assert(run("mb2-bclk-refresh", inputs("[]", R"(,"refresh_clock_gate":1,"refresh_tail_reached":true)")).error);
    auto wrong = inputs(returned);
    wrong.replace(wrong.find("windows"), 7, "linux");
    assert(run("mb2-apply-bclk", wrong).error);
    wrong = inputs(returned);
    wrong.replace(wrong.find("false"), 5, "true");
    assert(run("mb2-apply-bclk", wrong).error);
}

// These replay inputs contain only strings, booleans, nonnegative integers,
// arrays, and objects. Feed the original inputs directly to the public decoder.
std::string json(const Json &v) {
    if (v.kind == Json::String) return quote(v.text);
    if (v.kind == Json::Boolean || v.kind == Json::Number) return v.text;
    if (v.kind == Json::Null) return "null";
    const bool array = v.kind == Json::Array;
    std::string out = array ? "[" : "{";
    if (array) for (const auto &entry : v.items) out += (out.size() == 1 ? "" : ",") + json(entry);
    else for (const auto &entry : v.members)
        out += (out.size() == 1 ? "" : ",") + quote(entry.first) + ":" + json(entry.second);
    return out + (array ? "]" : "}");
}

void compareOriginal(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    assert(file);
    const std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto report = capture_json::Parser(data, 4u * 1024u * 1024u, 262144u).parse();
    const auto &cases = report.at("cases").items;
    assert(!cases.empty());
    for (const auto &c : cases) {
        const bool apply = c.at("action").text == "apply";
        std::string extra = R"(,"fch":)" + json(c.at("initial_fch"));
        extra += apply ? R"(,"refused_mmio_writes":)" + json(c.at("refused_writes")) :
                         R"(,"refresh_clock_gate":)" + json(c.at("refresh_clock_gate"));
        const auto in = inputs(json(c.at("read_replies")), extra, c.at("clk1").text, c.at("clk0").text);
        const auto r = decodeBoardPanelCapture(capture(apply ? "mb2-apply-bclk" : "mb2-bclk-refresh", in));
        const auto &e = c.at("expected");
        assert(!r.error && field(r, "d1_5").display == e.at("clk1_display").text &&
               field(r, "d1_6").display == e.at("clk0_display").text && !field(r, "d1_6").visible);
        assert((field(r, "d1_5").raw == "QLineEdit::setText") == !e.at("updated_controls").items.empty());
        const auto &samples = e.at("sample_returns").items;
        assert(samples.size() == capture_json::uint(e.at("read_count"), 2));
        for (std::size_t i = 0; i < samples.size(); ++i) {
            const auto &call = samples[i];
            const auto word = call.has("word") ? capture_json::uint(call.at("word"), UINT32_MAX) : 0u;
            assert(field(r, i == 0 ? "fch_read_index" : "fch_read_fraction").display ==
                   std::to_string(i == 0 ? (word >> 4) & 511u : (word >> 25) & 15u));
        }
        if (e.at("pending_sample").kind != Json::Null) {
            const auto pending = capture_json::uint(e.at("pending_sample"), 1);
            assert(field(r, pending ? "fch_read_fraction" : "fch_read_index").display == "Awaiting reply");
        }
        const auto &writes = e.at("mmio_writes").items;
        for (std::size_t i = 0; i < writes.size(); ++i) {
            const std::string key = "fch_write_" + std::to_string(i);
            const auto &op = field(r, key);
            const auto &row = writes[i].items;
            assert(std::stoul(op.label.substr(4), nullptr, 16) == capture_json::uint(row[0], 255));
            assert(std::stoul(op.raw, nullptr, 16) == capture_json::uint(row[1], UINT32_MAX));
            assert((op.display == "Accepted") == (row[2].text == "true"));
        }
        assert(!find(r, "fch_write_" + std::to_string(writes.size())));
        if (apply) for (const auto &reg : e.at("final_fch").members) {
            const auto &value = field(r, "fch_" + reg.first).display;
            assert(std::stoul(value, nullptr, 16) == capture_json::uint(reg.second, UINT32_MAX));
        }
    }
    std::cout << cases.size() << " original Apply and refresh cases matched\n";
}
}

int main(int argc, char **argv) {
    std::ofstream matrix;
    if (argc == 3) {
        matrix.open(argv[2], std::ios::binary);
        assert(matrix);
    }
    allPairs(argc == 3 ? &matrix : nullptr);
    routesAndStops();
    std::cout << independentCases << " independent WRX90E FCH panel inputs passed\n";
    if (argc >= 2) compareOriginal(argv[1]);
    assert(!matrix.is_open() || matrix.good());
    return EXIT_SUCCESS;
}
