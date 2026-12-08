// SPDX-License-Identifier: GPL-2.0-only
#include "r5_w790_a.h"
#include "bounded_json.h"
#include "w790_vrm152c.h"

#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace octool::core;
namespace {
using Edits = std::map<std::string, std::string>;
const char apply[] = "vcore-fivra-ocp-apply", refresh[] = "vcore-fivra-ocp-refresh";
unsigned cases = 0;
void expect(bool ok) {
    if (!ok) throw std::runtime_error("W790 VCore/FIVRA OCP simulation mismatch");
}
std::string flags(unsigned mask) {
    return std::string("[") + ((mask & 1u) ? "true" : "false") + "," + ((mask & 2u) ? "true" : "false") + "]";
}
std::string inputs(bool windows, const std::string &device = "", const std::string &edits = "") {
    return std::string(R"({"source_build":")") + (windows ? "windows-1506" : "linux-1506") +
        R"(","prior_display":{"label_26":"71","label_27":"72"},)" + edits +
        R"("device":{"address":190,"command":70,"page_words":[4660,62550])" + device + "}}";
}
std::string edit(const char *a, const char *b) {
    return std::string(R"("edits":{"lineEdit_14":")") + a + R"(","lineEdit_15":")" + b + R"("},)";
}
BoardPanelResult decode(const char *action, const std::string &json, const Edits *overrides = nullptr,
                        const char *board = "w790") {
    const auto root = capture_json::Parser(json).parse();
    BoardPanelResult result;
    result.board = board;
    result.action = action;
    result.w790PanelEdits = decodeW790VcoreFivraOcp(action, root, result, overrides);
    ++cases;
    return result;
}
const BoardPanelField &field(const BoardPanelResult &result, const char *name) {
    for (const auto &f : result.fields) if (f.control == name) return f;
    throw std::runtime_error(std::string("Missing original control ") + name);
}
std::string statuses(unsigned zeros, unsigned ready) {
    std::string text = "[";
    for (unsigned i = 0; i < zeros + ready; ++i) {
        if (i) text += ',';
        text += i < zeros ? "0" : "128";
    }
    return text + "]";
}
void portReads() {
    struct Poll { unsigned zeros, ready, submits; };
    const Poll polls[] = {{0,1,1}, {49,1,1}, {50,2,2}, {51,1,1}, {52,0,1}};
    for (const auto &p : polls) {
        for (unsigned edge = 0; edge <= 2; ++edge) {
            // The alternate bank switch after ready occurs at the final ready sample.
            if (edge == 2 && (!p.ready || p.submits > 1)) continue;
            for (unsigned missing : {256u, 0u, 7u}) {
                for (const bool windows : {false,true}) {
                    const auto samples = statuses(p.zeros, p.ready);
                    auto device = std::string(R"(,"read_ports":[{"status_reads":)") + samples;
                    if (edge) {
                        device += std::string(R"(,"switch_after":")") + (edge == 1 ? "low" : "ready") +
                            R"(","alternate_bank":7,"alternate_word":43896)";
                    }
                    if (missing != 256) device += R"(,"missing_high_bank":)" + std::to_string(missing);
                    const auto got = decode(refresh, inputs(windows, device + "},null]"));
                    const unsigned selected = windows ? 1u : 3 * p.submits + p.zeros + p.ready + 2;
                    const auto &read = field(got, "vcore_ocp_read");
                    expect(read.raw.find("bank_selects=" + std::to_string(selected) + " ") != std::string::npos);
                    expect(read.raw.find("submissions=" + std::to_string(p.submits) + " ") != std::string::npos);
                    if (missing == (windows && edge ? 7u : 0u)) {
                        expect(read.display == "High byte unavailable" && field(got,"label_26").display == "71" &&
                               field(got,"label_27").display == "72" && got.fields.size() == 3);
                    } else {
                        const unsigned word = !windows || !edge ? 0x1234u : (edge == 1 ? 0xab34u : 0xab78u);
                        expect(read.display == std::to_string(word) && field(got,"label_26").display == std::to_string(word & 4095u));
                        expect(field(got,"label_27").display == "1110");
                    }
                }
            }
        }
    }
    for (unsigned n = 0; n < 52; ++n) {
        for (const bool windows : {false,true}) {
            const auto device = std::string(R"(,"read_ports":[null,{"status_reads":)") + statuses(n, 0) + "}]";
            const auto got = decode(apply, inputs(windows, device, edit("", "")));
            expect(field(got,"fivra_ocp_read").display == "Awaiting EC status" && field(got,"label_26").display == "71" &&
                   field(got,"label_27").display == "72" && got.fields.front().display == "Applied!");
        }
    }
}
void editable() {
    struct Conversion { const char *text, *display; };
    const Conversion qt[] = {{"","564"},{"0","0"},{"1.5","0"},{"-1","0"},{"   ","0"},{"3071","3071"},
        {"3072","3071"},{"4294967295","3071"},{"4294967296","0"},{"\\t+024\\r","24"},{"\\u00a0+44","44"}};
    for (const auto &row : qt) {
        for (const bool windows : {false,true}) {
            const auto got = decode(apply, inputs(windows, "", edit(row.text, "42")));
            expect(field(got,"label_26").display == row.display && field(got,"label_27").display == "42");
        }
    }
    const Edits newTexts{{"lineEdit_14","100"},{"lineEdit_15",""}};
    const auto got = decode(apply, inputs(true, "", edit("", "200")), &newTexts);
    expect(got.w790PanelEdits == newTexts && field(got,"label_26").display == "100" && field(got,"label_27").display == "1110");
}
void pageWrites() {
    for (unsigned initial = 0; initial < 2; ++initial) {
        for (unsigned select = 0; select < 16; ++select) {
            for (unsigned writer = 0; writer < 4; ++writer) {
                for (const bool windows : {false,true}) {
                    auto d = std::string(R"(,"initial_page":)") + std::to_string(initial) +
                        R"(,"write_page_select_accepts":)" + flags(select) + R"(,"read_page_select_accepts":)" + flags(select >> 2) +
                        R"(,"write_word_accepts":)" + flags(writer);
                    const auto got = decode(apply, inputs(windows, d, edit("123","456")));
                    const unsigned p0 = (select & 1u) ? 0u : initial;
                    const unsigned p1 = (select & 2u) ? 1u : p0;
                    std::array<unsigned,2> words{{0x1234,0xf456}};
                    if (writer & 1u) words[p0] = 123;
                    if (writer & 2u) words[p1] = 456;
                    // Either accepted 0xbe load-line selector leaves the page at zero.
                    constexpr unsigned read0 = 0;
                    const unsigned read1 = (select & 8u) ? 1u : 0u;
                    expect(field(got,"pushButton_2").display == "Applied!" &&
                           field(got,"label_26").display == std::to_string(words[read0] & 4095u) &&
                           field(got,"label_27").display == std::to_string(words[read1] & 4095u));
                    expect((field(got,"lineEdit_15").raw.find("rejected]") != std::string::npos) == !(select & 2u));
                    expect((field(got,"vcore_ocp_read").raw.find("rejected]") != std::string::npos) == !(select & 4u));
                }
            }
        }
    }
    for (unsigned loadline = 0; loadline < 4; ++loadline) {
        for (unsigned initial = 0; initial < 2; ++initial) {
            for (unsigned ocp = 0; ocp < 4; ++ocp) {
                for (const bool windows : {false,true}) {
                    const auto got = decode(refresh, inputs(windows, std::string(R"(,"initial_page":)") + std::to_string(initial) +
                        R"(,"loadline_read_page_select_accepts":)" + flags(loadline) + R"(,"read_page_select_accepts":)" + flags(ocp)));
                    // Original selector requests are 0,0,0,1. Starting at page 1, either
                    // LL selector (including the second alone) can establish page 0.
                    const unsigned firstPage = loadline != 0 || (ocp & 1u) ? 0u : initial;
                    const unsigned secondPage = (ocp & 2u) ? 1u : firstPage;
                    expect(field(got,"label_26").display == (firstPage ? "1110" : "564"));
                    expect(field(got,"label_27").display == (secondPage ? "1110" : "564"));
                }
            }
        }
    }
}
void loadlineEncoding() {
    const unsigned original[2][8] = {
        {0xc88c,0xc86c,0xc85e,0xc84d,0xc840,0xc82a,0xc815,0xc800},
        {0xc880,0xc859,0xc84a,0xc83b,0xc82b,0xc81c,0xc80d,0xc800}
    };
    const unsigned patch[2][4] = {{0x96,0xbd,0x5f,0x77},{0x8c,0x6e,0x82,0x88}};
    for (unsigned channel = 0; channel < 2; ++channel) {
        for (unsigned level = 1; level <= 8; ++level) {
            const auto word = w790VcoreFivraLoadlineWord(channel, std::to_string(level));
            expect(word == original[channel][level-1] && w790VcoreFivraLevel(channel, word) == level);
            if (level < 8) expect(w790VcoreFivraLevel(channel, word-1) == level+1);
            std::vector<unsigned> bytes(20, 0x42);
            w790PatchVcoreFivraF2(channel, bytes);
            for (unsigned i = 0; i < bytes.size(); ++i)
                expect(bytes[i] == (i >= 10 && i < 14 ? patch[channel][i-10] : 0x42));
            ++cases;
        }
        for (const std::string text : {"0","9","bad","-5","4294967296"}) {
            expect(w790VcoreFivraLoadlineWord(channel, text) == original[channel][0]);
            ++cases;
        }
    }
}
void rejects(const char *action, const std::string &json, const Edits *overrides = nullptr, const char *board = "w790") {
    try { decode(action, json, overrides, board); }
    catch (const std::invalid_argument &) { ++cases; return; }
    throw std::runtime_error("Unexpectedly accepted W790 capture");
}
void invalid() {
    const std::string deviceErrors[] = {
        R"(,"write_page_select_accepts":[false,true])", R"(,"initial_page":2)",
        R"(,"read_ports":[null])", R"(,"read_ports":[[1],null])",
        R"(,"read_ports":[{"switch_after":"word"},null])", R"(,"read_ports":[{"switch_after":"low"},null])",
        R"(,"read_ports":[{"switch_after":"low","alternate_bank":0,"alternate_word":42},null])",
        R"(,"read_ports":[{"alternate_word":42},null])", R"(,"read_ports":[{"missing_high_bank":256},null])",
        R"(,"read_ports":[{"status_reads":[256]},null])", R"(,"read_ports":[{"status_reads":[128,128]},null])",
        R"(,"write_word_accepts":[0,1])", R"(,"loadline_read_page_select_accepts":[true])"
    };
    for (const auto &d : deviceErrors) rejects(apply, inputs(true,d,edit("1","2")));
    const Edits wrong{{"lineEdit_22","1"}};
    rejects(apply, inputs(true, "", edit("1","2")), &wrong);
    rejects(refresh, inputs(true), nullptr, "w890");
    rejects(refresh, inputs(false, "", edit("1","2")));
    rejects(apply, inputs(false));
    auto bad = inputs(true);
    bad.replace(bad.find("windows-1506"),12,"other");
    rejects(refresh, bad);
    bad = inputs(false);
    bad.replace(bad.find("190"),3,"188");
    rejects(refresh, bad);
}

void compareOriginalPages(const char *path) {
    std::ifstream input(path, std::ios::binary);
    expect(input.good());
    const std::string data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    const auto archive = capture_json::Parser(data).parse();
    const auto &rows = archive.at("rows");
    expect(rows.items.size() == 32 && archive.at("both_builds_match").text == "true");
    for (const auto &row : rows.items) {
        const unsigned initial = capture_json::uint(row.at("initial"), 1), mask = capture_json::uint(row.at("mask"), 15);
        const auto &values = row.at("displays").items;
        const auto &pages = row.at("actual_pages").items;
        expect(values.size() == 4 && pages.size() == 4);
        for (const bool windows : {false,true}) {
            const auto d = std::string(R"(,"initial_page":)") + std::to_string(initial) +
                R"(,"loadline_read_page_select_accepts":)" + flags(mask) +
                R"(,"read_page_select_accepts":)" + flags(mask >> 2);
            const auto got = decode(refresh, inputs(windows,d));
            for (unsigned i = 0; i < 2; ++i) {
                const auto &f = field(got, i ? "label_27" : "label_26");
                expect(f.display == values[i+2].text &&
                       f.raw.find("0xbe/page" + pages[i+2].text + "[0x46]") == 0);
            }
        }
    }
}
}

int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "--page-oracle") {
        compareOriginalPages(argv[2]);
        std::cout << cases << " original four-reader sequences matched the simulated OCP labels and pages\n";
        return 0;
    }
    expect(argc == 1);
    portReads();
    editable();
    pageWrites();
    loadlineEncoding();
    invalid();
    std::cout << cases << " W790 VCore/FIVRA simulated cases passed\n";
}
