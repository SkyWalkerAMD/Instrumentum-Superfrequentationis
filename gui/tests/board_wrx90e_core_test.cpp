// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_tr5.h"
#include "tr5_first_apply.h"
#include <array>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <iostream>

using namespace octool::core;
namespace {
const char product[] = "Pro WS WRX90E-SAGE SE";
struct Vector {
    std::array<std::uint8_t, 6> clock;
    std::array<std::uint8_t, 5> ec;
    bool probeD2;
    const char *clk1, *clk0;
    unsigned vcore, offset;
};
// Expected strings and integer label arguments come from the original code
// replay in docs/validation/six-wrx90e.json, including its zero-divisor case.
const Vector vectors[] = {
    {{{16, 0, 0, 0, 99, 49}}, {{1, 2, 1, 0, 7}}, true, "100", "200", 1535, 35},
    {{{8, 0, 0, 0, 2, 4}}, {{1, 2, 2, 0, 7}}, true, "4000", "2222.22", 0, 35},
    {{{0, 0, 0, 0, 100, 50}}, {{1, 2, 3, 0, 7}}, false, "100", "200", 0, 35},
    {{{0, 0, 0, 0, 0, 100}}, {{0, 0, 4, 0, 1}}, true, "inf", "100", 0, 5},
    {{{255, 255, 255, 255, 255, 255}}, {{255, 255, 255, 255, 255}}, true, "36.9004", "36.9004", 327920, 327675},
    {{{1, 2, 3, 4, 37, 8}}, {{0, 1, 0, 1, 2}}, true, "269.811", "1240.23", 250, 1290}
};

void originalRefresh() {
    for (const auto &v : vectors) {
        Tr5ClockFixture fixture;
        fixture.fd1.assign(v.clock.begin(), v.clock.begin() + 5);
        fixture.fd0 = fixture.fd1;
        fixture.fd0[4] = v.clock[5];
        const auto result = refreshTr5Clocks(0x1022, product, fixture, v.probeD2);
        assert(!result.error && result.board == Tr5Board::Wrx90e);
        assert(result.fd1.text == v.clk1 && result.fd0.text == v.clk0);
        assert(result.fd1.visible && result.fd0.visible == v.probeD2);
        assert(std::isinf(result.fd1.value) == (result.fd1.text == "inf"));
        assert(result.accesses.size() == 12);
        for (unsigned channel = 0; channel < 2; ++channel) {
            const auto i = channel * 6;
            const auto &select = result.accesses[i];
            assert(select.write && select.device == 0xd2 && select.reg == 0xfd && select.value == 1);
            const auto &bytes = channel == 0 ? fixture.fd1 : fixture.fd0;
            for (unsigned b = 0; b < 5; ++b) {
                const auto &read = result.accesses[i + 1 + b];
                const unsigned reg = b < 4 ? 0xe7 - b : (channel == 0 ? 0xf0 : 0xe0);
                assert(!read.write && read.device == 0xd2 && read.reg == reg && read.value == bytes[b]);
            }
        }
        const auto ec = refreshTr5Vcore0(0x1022, product, {v.ec.begin(), v.ec.end()});
        assert(!ec.error && ec.vcoreDisplay == v.vcore && ec.offsetDisplay == v.offset);
        assert(ec.accesses.size() == 6 && ec.accesses[0].write && ec.accesses[0].reg == 2);
        assert(ec.accesses[0].bank == 4 && ec.accesses[0].value == 0);
        const unsigned registers[] = {7, 8, 5, 9, 10};
        for (unsigned i = 0; i < 5; ++i) {
            const auto &read = ec.accesses[i + 1];
            assert(!read.write && read.reg == registers[i] && read.bank == 4 && read.value == v.ec[i]);
        }
    }
}

void routeAndInputBoundaries() {
    const Tr5ClockFixture changing{{0, 0, 0, 0, 100}, {128, 0, 0, 0, 120}};
    const auto fd = refreshTr5Clocks(0x1002, product, changing);
    assert(!fd.error && fd.fd1.text == "100" && fd.fd0.text == "78.125");
    assert(fd.fd1.fraction == 0 && fd.fd0.fraction == 0x80000000u);
    assert(matchTr5Board(0x1002, "TRX50 / WRX90E") == Tr5Board::Wrx90e);
    assert(matchTr5Board(0x1022, "WRX90E / TRX50") == Tr5Board::Wrx90e);
    assert(matchTr5Board(0x1022, "WRX90") == Tr5Board::Unsupported);
    assert(matchTr5Board(0x1022, "Asus TRX50-SAGE") == Tr5Board::Trx50);
    const auto shared = refreshTr5Clocks(0x1022, "Asus TRX50-SAGE", changing);
    assert(!shared.error && shared.fd0.text == fd.fd0.text);
    const auto wrongCase = refreshTr5Clocks(0x1022, "Pro WS wrx90e-SAGE SE", changing);
    assert(wrongCase.error == -ENODEV && wrongCase.accesses.empty());
    const auto wrongPci = refreshTr5Vcore0(0x8086, product, {1, 2, 1, 0, 7});
    assert(wrongPci.error == -ENODEV && wrongPci.accesses.empty());
    for (unsigned size : {0u, 4u, 6u}) {
        auto bad = changing;
        bad.fd0.resize(size);
        const auto clock = refreshTr5Clocks(0x1022, product, bad);
        const auto ec = refreshTr5Vcore0(0x1022, product, bad.fd0);
        assert(clock.error == -EINVAL && clock.accesses.empty() && clock.fd1.text.empty());
        assert(ec.error == -EINVAL && ec.accesses.empty());
    }
}

BoardPanelResult openCapture(const std::string &action, const std::string &inputs,
                             const std::string &dmi = product) {
    return decodeBoardPanelCapture("{\"schema\":1,\"board\":\"wrx90e\",\"pci_vendor\":4130,"
                                 "\"dmi_product\":\"" + dmi + "\",\"action\":\"" + action +
                                 "\",\"inputs\":" + inputs + "}");
}

void panelControls() {
    const std::string clock = R"({"fd1":[16,0,0,0,99],"fd0":[16,0,0,0,49],"responds_at_d2":false})";
    auto panel = openCapture("clocks-refresh", clock);
    assert(!panel.error && panel.panel == "tr5_mb2" && panel.fields.size() == 2);
    assert(panel.fields[0].control == "d1_5" && panel.fields[0].label == "CLK1" && panel.fields[0].display == "100");
    assert(panel.fields[0].visible && panel.fields[0].raw == "E7..E4=0x10000000 F0=0x63");
    assert(panel.fields[1].control == "d1_6" && panel.fields[1].label == "CLK0" && panel.fields[1].display == "200");
    assert(!panel.fields[1].visible && panel.fields[1].raw == "E7..E4=0x10000000 E0=0x31");
    const std::string ec = R"({"ec_selector0":[1,2,1,0,7]})";
    panel = openCapture("vcore0-refresh", ec);
    assert(!panel.error && panel.fields.size() == 2);
    assert(panel.fields[0].control == "label_8" && panel.fields[0].label == "Vcore0" && panel.fields[0].display == "1535");
    assert(panel.fields[1].control == "label_40" && panel.fields[1].label == "Core0 Offset" && panel.fields[1].display == "35");
    for (const auto &rejected : {
        openCapture("clocks-refresh", clock, "Pro WS TRX50-SAGE"),
        openCapture("clocks-refresh", R"({"fd1":[0,0,0,0,99],"fd0":[0,0,0,3]})"),
        openCapture("clocks-refresh", R"({"responds_at_d2":1,"fd1":[0,0,0,0,99],"fd0":[0,0,0,0,3]})"),
        openCapture("vcore0-refresh", R"({"ec_selector0":[1,2,1,0,256]})"),
        openCapture("vcore0-refresh", R"({"ec_selector0":[1,2,1,0]})")
    }) assert(rejected.error && rejected.fields.empty());
}

void firstApplyOriginalVectors() {
    // Numeric expectations come from tr5-first-apply-fields.json (native Qt and original slot).
    struct EditVector { std::string voltage, offset; unsigned vcoreDisplay, offsetDisplay; };
    const EditVector cases[] = {
        {"", "", 1535, 35}, {"1540", "-35", 1540, 35}, {"1536", "", 1535, 35},
        {" ", "-35", 65535, 35}, {"", "-35", 1535, 327645}, {"", u8"\u221236", 1535, 327645},
        {"", "-2147483648", 1535, 131075}, {"", "2147483648", 1535, 0},
        {u8"\u00a0+1535\u3000", "", 1535, 35}, {std::string("7\0x", 3), "", 65535, 35},
        {"-1", "", 65535, 35}, {"4294967296", "", 65535, 35}, {"244", "", 65780, 35},
        {"245", "", 0, 35}
    };
    for (const auto &c : cases) for (bool accepts : {false,true}) {
        Tr5FirstApplyBus bus({{1,2,1,0,7}},{{0x31,0xff,0x44,0xa0}}, accepts);
        const auto run = runTr5FirstApply(bus, c.voltage, c.offset, true);
        assert(run.vcoreDisplay == (accepts ? c.vcoreDisplay : 1535));
        assert(run.offsetDisplay == (accepts ? c.offsetDisplay : 35));
        assert(run.enableByte == (accepts ? 0xa8 : 0xa0));
        assert(run.noticeAfter == run.editEnd + 8 && bus.transfers.size() == run.noticeAfter + 7);
        assert(run.editEnd == (c.voltage.empty() && c.offset.empty() ? 0u : 4u));
        if (run.editEnd) {
            assert(bus.transfers[0].reg == 2 && bus.transfers[1].reg == (c.voltage.empty() ? 9 : 7));
            assert(bus.transfers[0].accepted && bus.transfers[1].accepted == accepts);
            assert(bus.transfers[3].reg == 3 && bus.transfers[3].value == (c.voltage.empty() ? 2 : 1));
        }
        const unsigned reads[] = {7,8,5,9,10,0x5d};
        assert(bus.transfers[run.noticeAfter].write && bus.transfers[run.noticeAfter].reg == 2 &&
               bus.transfers[run.noticeAfter].accepted);
        for (unsigned i = 0; i < 6; ++i) {
            const auto &read = bus.transfers[run.noticeAfter + 1 + i];
            assert(!read.write && read.reg == reads[i] && read.bank == (i == 5 ? 2 : 4));
        }
    }
}

const BoardPanelField &feedback(const BoardPanelResult &result, const std::string &control) {
    for (const auto &row : result.fields)
        if (row.control == control) return row;
    assert(false && "Missing original readback control");
    return result.fields.at(0);
}

void firstApplyAllControls() {
    // Distinct optional register sets let the same capture cover all twelve controls.
    const std::string state = R"({"ec_selector0":[1,2,1,0,7],"enable_ec":{"58":49,"5c":255,"59":68,"5d":160},)"
        R"("ec_selectors":{"1":[0,1,3,1,0],"2":[0,3,0,0,8],"3":[2,0,1,0,9],"4":[0,4,2]},)"
        R"("smb_22":{"1":129,"2":128},"ec_tmc":[0,0],"checked":false,"edits":)";
    const auto original = openCapture("first-apply", state + "{}}");
    assert(!original.error && original.firstEdits.fields.size() == 12);
    const char *names[] = {"label_8","label_9","label_10","label_11","label_12","label_14","label_25","label_35",
                           "label_40","label_42","label_47","label_48"};
    const unsigned expected[] = {1535,0,2805,1800,260,1100,995,2400,35,1280,45,40};
    for (unsigned i = 0; i < 12; ++i) assert(feedback(original,names[i]).display == std::to_string(expected[i]));
    const auto gate = openCapture("first-apply", state +
        R"({"lineEdit_2":"1250","lineEdit_20":"10","lineEdit_21":"10","lineEdit_22":"10","lineEdit_23":"10"}})");
    assert(!gate.error && feedback(gate,"label_40").display == "10" && feedback(gate,"label_42").display == "1280");
    assert(feedback(gate,"label_47").display == "45" && feedback(gate,"label_48").display == "40");
    struct Special { const char *text; unsigned pll, mc, c1v0, tmcWord; };
    const Special cases[] = {{"0",1280,0,640,0},{"1799",1800,1796,845,287},{"3080",1800,3078,840,492},
        {"2147483647",2040,155644,595,57671},{"2147483648",1800,100355,515,57671},{"4294967295",1280,0,640,49807}};
    for (const auto &c : cases) {
        auto norm = state;
        norm.replace(norm.find("\"4\":[0,4,2]"), 11, "\"4\":[0,4,0]");
        const std::string n = c.text;
        const auto r = openCapture("first-apply", norm + "{\"lineEdit_4\":\"" + n + "\",\"lineEdit_7\":\"" +
            n + "\",\"lineEdit_12\":\"" + n + "\",\"lineEdit_17\":\"" + n + "\"}}");
        assert(!r.error && feedback(r,"label_11").display == std::to_string(c.pll));
        assert(feedback(r,"label_14").display == std::to_string(c.mc) && feedback(r,"label_25").display == std::to_string(c.c1v0));
        assert(feedback(r,"label_35").display == "2400");
        unsigned word = 0, writes = 0;
        for (const auto &row : r.fields) if (row.control == "lineEdit_17") {
            word = (word << 8) | std::stoul(row.raw.substr(row.raw.rfind('=')+1), nullptr, 16);
            ++writes;
        }
        assert(writes == 2 && word == c.tmcWord);
    }
}

void firstApplyIndependentEnable() {
    const std::string inputs = R"({"ec_selector0":[1,2,1,0,7],"enable_ec":{"58":49,"5c":255,"59":68,"5d":160},)"
        R"("edits":{"lineEdit":"1540"},"checked":true,)";
    const auto changed = openCapture("first-apply", inputs + "\"enable_readback\":16}");
    assert(!changed.error && changed.firstEdits.checked == 1 && changed.firstEnableReadback == 0);
    assert(feedback(changed,"pushButton").display == "Applied!" && changed.fields.back().display == "false");
    assert(changed.fields.back().raw == "EC[bank=0x02 reg=0x5d]=0x10");
    const auto early = openCapture("first-apply", inputs + R"("enable_wait":{"phase":"apply","reg":88}})");
    assert(!early.error && early.firstEnableReadback == -1 && early.fields.size() == 6);
    assert(early.fields[3].control == "lineEdit" && early.fields[4].label == "EC read");
    assert(early.fields[5].label == "Pending EC read");
    for (const auto &row : early.fields) assert(row.control != "pushButton" && row.control != "label_8");
    const auto late = openCapture("first-apply", inputs + R"("enable_wait":{"phase":"refresh","reg":93}})");
    assert(!late.error && late.firstEnableReadback == -1 && feedback(late,"label_8").display == "1540");
    assert(feedback(late,"pushButton").display == "Applied!" && late.fields.back().display == "Waiting for data");
    for (const auto &bad : {openCapture("first-apply", inputs + "\"enable_readback\":256}"),
                            openCapture("first-apply", inputs + R"("enable_wait":{"phase":"refresh","reg":92}})")})
        assert(bad.error && bad.fields.empty() && bad.firstEnableReadback == -1);
}
}
int main() {
    originalRefresh();
    routeAndInputBoundaries();
    panelControls();
    firstApplyOriginalVectors();
    firstApplyAllControls();
    firstApplyIndependentEnable();
    std::cout << "WRX90E tr5_mb2 clock and EC mock refresh passed\n";
}
