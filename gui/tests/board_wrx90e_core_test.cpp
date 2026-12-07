// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_tr5.h"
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
}
int main() {
    originalRefresh();
    routeAndInputBoundaries();
    panelControls();
    std::cout << "WRX90E tr5_mb2 clock and EC mock refresh passed\n";
}
