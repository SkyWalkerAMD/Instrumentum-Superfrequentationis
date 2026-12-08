// SPDX-License-Identifier: GPL-2.0-only
#include "../core/board_panel.h"
#include "../core/bounded_json.h"
#include "../core/r6_trx50_a.h"
#include <algorithm>
#include <cassert>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace {
using namespace octool::core;
using capture_json::Json;
Json parse(const std::string &input) { return capture_json::Parser(input).parse(); }

Json fallback() {
    return parse(R"({"source":"linux","tr5_bdf":262,"shimada":false,
        "probe_6c":false,"probe_88":false,"probe_a0":false,"clock_readbacks":[102,100],
        "initial_ec_mode":165,"initial_pages":{"88":1,"a0":1},
        "words":{"88":[51425,51201],"a0":[51228,51340]},
        "reply":{"vcore":"5aa57d00","offset":"a55aff99"},"checkbox_readback":false,
        "prior_display":{"label_8":"earlier","label_40":"earlier offset","label_20":"old 0","label_27":"old 1"}})");
}
Json click() {
    return parse(R"({"source":"linux","probe_status":1,"initial_ec_mode":165,
        "edits":{"lineEdit_8":"4","lineEdit_13":"8"},"initial_pages":{"88":1,"a0":1},
        "words":{"88":[51425,51395],"a0":[51253,51228]},
        "prior_display":{"label_20":"old 0","label_27":"old 1"}})");
}
BoardPanelResult simulate(const Json &in, bool mainWindow = false, bool wrx = false,
                          const std::map<std::string,std::string> *edits = nullptr) {
    BoardPanelResult out;
    out.board = mainWindow ? (wrx ? "wrx90e" : "trx50") : "tr5";
    out.dmiProduct = mainWindow ? (wrx ? "WRX90E" : "TRX50") : "Pro WS trx50-SAGE WIFI";
    out.action = mainWindow ? "paged-loadline-apply" : "fallback-power-refresh";
    out.pciVendor = 0x1022;
    decodeR6Trx50A(in, out, edits);
    return out;
}
std::string display(const BoardPanelResult &r, const char *control) {
    const auto it = std::find_if(r.fields.begin(), r.fields.end(),
        [&](const BoardPanelField &v) { return v.control == control; });
    assert(it != r.fields.end());
    return it->display;
}
std::string octet(unsigned x) {
    std::ostringstream out;
    out << std::hex << std::setw(2) << std::setfill('0') << (x & 255u);
    return out.str();
}
unsigned power() {
    unsigned cases = 0;
    for (unsigned flag : {0u, 1u, 255u})
        for (unsigned code : {0u, 1u, 26u, 27u, 100u, 101u, 102u, 180u, 181u, 410u, 411u, 4095u})
            for (unsigned offset : {0u, 1u, 127u, 128u, 255u}) {
                auto in = fallback();
                auto &replies = in.members.at("reply").members;
                replies.at("vcore").text = "77aa" + octet(code) + octet(0xf0 | (code >> 8));
                replies.at("offset").text = "55ee" + octet(offset) + "ac";
                in.members["coefficient_flag"] = parse(std::to_string(flag));
                const auto r = simulate(in);
                const int step = flag ? 10 : 5;
                const int v = code ? (49 + static_cast<int>(code)) * step : 0;
                const int delta = step * (static_cast<int>(offset) - (offset >= 128 ? 256 : 0));
                const bool show = (v > 750 && v < 2300) || offset == 0;
                assert(display(r, "label_8") == std::to_string(show ? v : 0));
                assert(display(r, "label_40") == std::to_string(show ? 0 : delta));
                assert(display(r, "power_ec_mode") == "2" && display(r, "label_21") == "8");
                ++cases;
            }
    for (unsigned bits = 0; bits < 8; ++bits) {
        auto in = fallback();
        for (unsigned i = 0; i < 3; ++i) {
            const char *keys[] = {"probe_6c", "probe_88", "probe_a0"};
            in.members[keys[i]] = parse((bits & (1u << i)) ? "true" : "false");
        }
        in.members["alternate_loadline_readback"] = parse("73");
        const auto r = simulate(in);
        assert(display(r, "power_controllers") == std::string(bits & 2 ? "0x88" : "0x84") +
                (bits & 4 ? " 0xa0" : " 0x90"));
        assert(display(r, "label_21") == (bits & 1 ? "73" : "8"));
        ++cases;
    }
    return cases;
}

unsigned faults() {
    unsigned cases = 0;
    for (const std::string phase : {"vcore", "offset"}) {
        for (unsigned n = 0; n <= 4; ++n) {
            auto in = fallback();
            in.members.at("reply").members.at(phase).text.resize(n * 2);
            auto r = simulate(in);
            assert(display(r, "power_outcome") == (n < 4 ? "waiting " + phase + "/reply/" + std::to_string(n) : "returned"));
            if (n < 4) assert(display(r, "d1_5") == "102" && display(r, "label_8") == "earlier");
            ++cases;
        }
        for (unsigned n = 0; n < 6; ++n) {
            auto in = fallback();
            in.members["abi_length"] = parse("{\"" + phase + "\":" + std::to_string(n) + "}");
            auto r = simulate(in);
            assert(display(r, "power_outcome") == (n < 4 ? "out_of_range " + phase : "returned"));
            assert(display(r, "power_ec_mode") == (n < 4 ? "0" : "2"));
            ++cases;
        }
    }
    for (const std::string phase : {"ll88p0", "ll88p1", "lla0p0"}) {
        for (const std::string point : {"select/status", "word/status", "word/0", "word/1"}) {
            auto in = fallback();
            in.members["wait"] = parse("\"" + phase + "/" + point + "\"");
            auto r = simulate(in);
            assert(display(r, "power_ec_mode") == "0" && display(r, "label_27") == "old 1");
            assert(display(r, "power_outcome") == "waiting " + phase + "/" + point);
            ++cases;
        }
    }
    return cases;
}

unsigned pages() {
    unsigned cases = 0;
    for (bool wrx : {false, true}) for (unsigned mask = 0; mask < 16; ++mask) {
        auto in = click();
        Json rejects = parse("{}");
        const char *keys[] = {"w0/page", "w1/page", "r0/page", "r1/page"};
        for (unsigned i = 0; i < 4; ++i) if (mask & (1u << i)) rejects.members[keys[i]] = parse("[1]");
        in.members["refuse"] = rejects;
        auto r = simulate(in, true, wrx);
        const bool old0 = (mask & 1) != 0, old1 = (mask & 2) != 0;
        assert(display(r, "word_88_0") == (old0 ? "51425" : "51340"));
        assert(display(r, "word_a0_0") == (old1 ? "51253" : "51201"));
        assert(display(r, "label_20") == (old0 && !(mask & 4) ? "1" : "4"));
        assert(display(r, "label_27") == (old1 && !(mask & 8) ? "6" : "8"));
        assert(display(r, "pushButton_2") == "Applied!");
        ++cases;
    }
    for (const std::string key : {"w0/page", "w1/page", "r0/page", "r1/page",
                                  "w0/word", "w1/word", "r0/word", "r1/word"}) {
        for (unsigned busy : {49u, 50u, 51u, 52u}) {
            auto in = click();
            in.members["busy"] = parse("{\"" + key + "\":[" + std::to_string(busy) + "]}");
            auto r = simulate(in, true);
            unsigned count = 0;
            for (const auto &field : r.fields) if (field.label == key) {
                if (++count == 1)
                    assert(field.display.find("polls=" + std::to_string(std::min(52u, busy + 1u))) == 0);
            }
            assert(count == (busy == 50 ? 2u : 1u));
            ++cases;
        }
    }
    for (const std::string key : {"r0/word/high", "r1/word/high"}) {
        auto in = click();
        in.members["wait"] = parse("\"" + key + "\"");
        const auto r = simulate(in, true);
        assert(display(r, "pushButton_2") == "Applied!" && display(r, "label_20") == "old 0");
        ++cases;
    }
    const std::map<std::string,std::string> edits{{"lineEdit_8",""},{"lineEdit_13","2"}};
    const auto r = simulate(click(), true, false, &edits);
    assert(display(r, "label_27") == "2" && display(r, "label_20") == "1");
    return cases + 1;
}

unsigned invalid() {
    unsigned count = 0;
    for (const auto &kv : std::map<std::string,std::string>{{"source", "\"windows\""}, {"probe_88", "1"},
              {"tr5_bdf", "-1"}, {"initial_pages", "{\"88\":2}"}, {"clock_readbacks","[]"},
              {"words","{\"88\":[23]}"}, {"reply","{\"vcore\":\"xz\",\"offset\":\"00\"}"},
              {"busy","{\"typo\":[1]}"}, {"refuse","{\"ll88p0/select\":[0]}"},{"wait","\"typo\""}}) {
        auto in = fallback();
        in.members[kv.first] = parse(kv.second);
        try { (void)simulate(in); assert(false); } catch (const std::invalid_argument &) {}
        ++count;
    }
    return count;
}
}

int main(int argc, char **argv) {
    if (argc == 2 && std::string(argv[1]) == "--batch") {
        std::string line;
        while (std::getline(std::cin, line)) {
            const auto r = octool::core::decodeBoardPanelCapture(line);
            std::cout << r.error << '\t' << r.panel << '\t' << r.fields.size() << '\n';
            for (const auto &field : r.fields)
                std::cout << field.control << '\t' << field.label << '\t' << field.raw << '\t' << field.display << '\n';
        }
        return 0;
    }
    assert(argc == 1);
    const unsigned volts = power(), failures = faults(), banked = pages(), bad = invalid();
    std::cout << volts << " voltage and probe cases, " << failures << " interruption cases, "
              << banked << " paged write cases, " << bad << " malformed captures; "
              << volts + failures + banked + bad << " total\n";
}
