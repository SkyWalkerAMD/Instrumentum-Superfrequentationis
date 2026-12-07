// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "tr5_loadline.h"
#include <cassert>
#include <iostream>

using namespace octool::core;

namespace {
const char trx50Dmi[] = "Pro WS TRX50-SAGE WIFI";
const char wrx90eDmi[] = "Pro WS WRX90E-SAGE SE";
using Devices = std::array<Tr5LoadlineDevice, 2>;

Tr5LoadlineSimulation simulate(std::uint8_t status, const Devices &devices,
                               const char *dmi = trx50Dmi) {
    return Tr5LoadlineSimulation(matchTr5Board(0x1022, dmi), status, devices);
}

void checkTransfer(const Tr5LoadlineResult &result, std::size_t start, Tr5LoadlineOp kind,
                   std::uint8_t address, std::uint16_t word, bool completed = true) {
    assert(start + 4 <= result.transfers.size());
    const auto &stop = result.transfers[start];
    assert(stop.kind == Tr5LoadlineOp::StopEc && stop.address == 4 && stop.reg == 0 && stop.value == 0);
    const auto &page = result.transfers[start + 1];
    assert(page.kind == Tr5LoadlineOp::SelectPage && page.address == address && page.reg == 0 && page.value == 0);
    const auto &data = result.transfers[start + 2];
    assert(data.kind == kind && data.address == address && data.reg == 0x28 && data.completed == completed);
    if (completed || kind == Tr5LoadlineOp::WriteWord) assert(data.value == word);
    const auto &restart = result.transfers[start + 3];
    assert(restart.kind == Tr5LoadlineOp::StartEc && restart.address == 4 &&
           restart.reg == 0 && restart.value == 2);
}

void probeAndRead() {
    const Devices devices{{Tr5LoadlineDevice(0xc88c), Tr5LoadlineDevice(0xc835)}};
    for (unsigned status = 0; status < 256; ++status) {
        for (const char *dmi : {trx50Dmi, wrx90eDmi}) {
            const auto r = simulate(static_cast<std::uint8_t>(status), devices, dmi).refresh();
            const auto a = (status % 32 == 0) ? 0xac : 0x88;
            const auto b = (status % 32 == 0) ? 0xb0 : 0xa0;
            assert(r.supported && !r.appliedNotice && r.transfers.size() == 8);
            checkTransfer(r, 0, Tr5LoadlineOp::ReadWord, a, 0xc88c);
            checkTransfer(r, 4, Tr5LoadlineOp::ReadWord, b, 0xc835);
            assert(r.readings[0].address == a && r.readings[1].address == b);
            assert(r.readings[0].available && r.readings[0].level == 4);
            assert(r.readings[1].available && r.readings[1].level == 6);
        }
    }
    auto wrong = simulate(0, devices, "Pro WS trx50-SAGE WIFI");
    assert(!wrong.refresh().supported && wrong.apply("2", "3").transfers.empty());
    assert(matchTr5Board(0x8086, trx50Dmi) == Tr5Board::Unsupported);
}

void decodeEveryRawWord() {
    // Unsigned word boundaries from rd_ll_tr5 at 0x3ad05b..0x3ad0b3.
    const unsigned maxima[] = {0xc81b, 0xc834, 0xc86f, 0xc88b, 0xc8a6, 0xc8c2, 0xc8e0, 0xffff};
    unsigned raw = 0;
    for (unsigned bucket = 0; bucket < 8; ++bucket) {
        for (; raw <= maxima[bucket]; ++raw) {
            const auto input = static_cast<std::uint16_t>(raw);
            const auto r = simulate(1, {{Tr5LoadlineDevice(0xffff), Tr5LoadlineDevice(input)}}).refresh();
            assert(r.readings[1].rawWord == input && r.readings[1].level == 8 - bucket);
            assert(r.readings[0].level == 1);
        }
    }
}

void editAndFeedback() {
    const Devices devices{{Tr5LoadlineDevice(0xc88c), Tr5LoadlineDevice(0xc835, true, false)}};
    auto sim = simulate(0xa0, devices);
    const auto mixed = sim.apply("2", "7");
    assert(mixed.appliedNotice && mixed.transfers.size() == 16);
    checkTransfer(mixed, 0, Tr5LoadlineOp::WriteWord, 0xac, 0xc8c3);
    checkTransfer(mixed, 4, Tr5LoadlineOp::WriteWord, 0xb0, 0xc81c, false);
    checkTransfer(mixed, 8, Tr5LoadlineOp::ReadWord, 0xac, 0xc8c3);
    checkTransfer(mixed, 12, Tr5LoadlineOp::ReadWord, 0xb0, 0xc835);
    assert(mixed.readings[0].level == 2 && mixed.readings[1].level == 6);
    const auto bothEmpty = sim.apply("", "");
    assert(bothEmpty.appliedNotice && bothEmpty.transfers.size() == 8 && bothEmpty.readings[0].level == 2);
    const auto secondOnly = sim.apply("", "0008");
    assert(secondOnly.transfers.size() == 12 && secondOnly.readings[0].level == 2);
    checkTransfer(secondOnly, 0, Tr5LoadlineOp::WriteWord, 0xb0, 0xc801, false);
    const auto missing = simulate(0x81, {{Tr5LoadlineDevice(0, false), Tr5LoadlineDevice(0)}}).apply("6", "");
    assert(missing.appliedNotice && !missing.readings[0].available && missing.readings[1].level == 8);
    checkTransfer(missing, 0, Tr5LoadlineOp::WriteWord, 0x88, 0xc835);
    checkTransfer(missing, 4, Tr5LoadlineOp::ReadWord, 0x88, 0, false);
}

void editText() {
    struct Example { std::string edit; std::uint16_t expected; };
    const Example samples[] = {
        {"1", 0xc8e1}, {"2", 0xc8c3}, {"3", 0xc8a7}, {"4", 0xc88c}, {"5", 0xc870},
        {"6", 0xc835}, {"7", 0xc81c}, {"8", 0xc801}, {"0000005", 0xc870}, {"\t+0007\r", 0xc81c},
        {"\xc2\xa0" "8" "\xe2\x80\xaf", 0xc801}, {"\xe3\x80\x80" "4", 0xc88c},
        {"0", 0xc8e1}, {"9", 0xc8e1}, {"-2", 0xc8e1}, {"2.0", 0xc8e1}, {"2,0", 0xc8e1},
        {"4294967298", 0xc8e1}, {"0x8", 0xc8e1}, {" ", 0xc8e1}, {"garbage", 0xc8e1},
        {std::string("8\0", 2), 0xc8e1}, {"\xef\xbc\x98", 0xc8e1}, {"6 2", 0xc8e1}
    };
    auto sim = simulate(0x1f, {{Tr5LoadlineDevice(0x1234), Tr5LoadlineDevice(0xffff)}});
    for (const auto &sample : samples) {
        const auto r = sim.apply(sample.edit, "");
        assert(r.appliedNotice && r.transfers.size() == 12);
        checkTransfer(r, 0, Tr5LoadlineOp::WriteWord, 0x88, sample.expected);
        checkTransfer(r, 4, Tr5LoadlineOp::ReadWord, 0x88, sample.expected);
    }
}

std::string capture(const std::string &action, const std::string &inputs, const char *dmi = trx50Dmi) {
    return "{\"schema\":1,\"board\":\"trx50\",\"pci_vendor\":4130,\"dmi_product\":\"" +
        std::string(dmi) + "\",\"action\":\"" + action + "\",\"inputs\":" + inputs + "}";
}

BoardPanelResult decode(const std::string &action, const std::string &inputs, const char *dmi = trx50Dmi) {
    return decodeBoardPanelCapture(capture(action, inputs, dmi));
}

void userEntry() {
    const std::string base = R"({"probe_status":0,"devices":[{"raw":51340},{"raw":51253,"accepts_write":false}])";
    const auto input = base + R"(,"vcore0":"2","vcore1":"7"})";
    const auto r = decode("loadline-apply", input);
    assert(!r.error && r.panel == "tr5_mb2" && r.fields.size() == 5);
    assert(r.vcore0Input == "2" && r.vcore1Input == "7");
    assert(r.fields[0].control == "lineEdit_8" && r.fields[0].raw == "0xac[0x28]=0xc8c3");
    assert(r.fields[1].control == "lineEdit_13" && r.fields[1].display == "Rejected by simulation");
    assert(r.fields[2].control == "pushButton_2" && r.fields[2].label == "Write" && r.fields[2].display == "Applied!");
    assert(r.fields[3].control == "label_20" && r.fields[3].label == "VCore0 LL" && r.fields[3].display == "2");
    assert(r.fields[4].control == "label_27" && r.fields[4].label == "VCore1 LL" && r.fields[4].display == "6");
    const auto fresh = decode("loadline-refresh", base + "}");
    assert(!fresh.error && fresh.fields.size() == 2 && fresh.fields[0].display == "4");
    assert(fresh.vcore0Input.empty() && fresh.vcore1Input.empty());
    for (const auto &source : {capture("loadline-apply", input), capture("loadline-refresh", base + "}")}) {
        const auto edited = simulateBoardLoadlineEdit(source, "8", "1");
        assert(!edited.error && edited.action == "loadline-apply" && edited.fields.size() == 5);
        assert(edited.vcore0Input == "8" && edited.vcore1Input == "1");
        assert(edited.fields[0].raw == "0xac[0x28]=0xc801" && edited.fields[1].raw == "0xb0[0x28]=0xc8e1");
        assert(edited.fields[3].display == "8" && edited.fields[4].display == "6");
        const auto repeated = simulateBoardLoadlineEdit(source, "", "");
        assert(!repeated.error && repeated.fields.size() == 3 && repeated.fields[0].display == "Applied!");
        assert(repeated.fields[1].display == "4" && repeated.fields[2].display == "6");
    }
    const auto hidden = decode("loadline-refresh",
        R"({"probe_status":129,"devices":[{"raw":65535,"readable":false},{"raw":0}]})");
    assert(!hidden.error && hidden.fields[0].raw == "0x88[0x28]" && hidden.fields[0].display == "Unavailable in simulation");
    assert(hidden.fields[1].raw == "0xa0[0x28]=0x0000" && hidden.fields[1].display == "8");
    for (const auto &bad : {
        simulateBoardLoadlineEdit(capture("enable-refresh", "{\"ec_5d_02\":8}"), "8", "1"),
        simulateBoardLoadlineEdit(capture("loadline-apply", base + "}"), "8", "1"),
        simulateBoardLoadlineEdit(capture("loadline-refresh", base + "}", wrx90eDmi), "8", "1"),
        decode("loadline-apply", base + "}"), decode("other", input), decode("loadline-apply", input, wrx90eDmi),
        decode("loadline-apply", input, "Pro WS trx50-SAGE WIFI"), decode("loadline-refresh", R"({"probe_status":2,"devices":[]})"),
        decode("loadline-refresh", R"({"probe_status":256,"devices":[{"raw":0},{"raw":0}]})"),
        decode("loadline-refresh", R"({"probe_status":2,"devices":[{"raw":65536},{"raw":0}]})"),
        decode("loadline-refresh", R"({"probe_status":0,"devices":[{"raw":0,"readable":1},{"raw":0}]})")}) {
        assert(bad.error && bad.fields.empty() && bad.vcore0Input.empty() && bad.vcore1Input.empty());
    }
}

void enableCheckbox() {
    // The original refresh branches on bit 3 alone (0x9cdfa0).
    for (unsigned raw = 0; raw < 256; ++raw) {
        const auto r = decode("enable-refresh", "{\"ec_5d_02\":" + std::to_string(raw) + "}");
        assert(!r.error && r.fields.size() == 1);
        const auto &field = r.fields.front();
        assert(field.control == "checkBox" && field.label == "Enable");
        assert(field.display == ((raw % 16 >= 8) ? "true" : "false"));
        if (raw == 8) assert(field.raw == "EC[bank=0x02 reg=0x5d]=0x08");
    }
    for (const char *bad : {"{}", "{\"ec_5d_02\":256}", "{\"ec_5d_02\":-1}", "{\"ec_5d_02\":true}"}) {
        const auto r = decode("enable-refresh", bad);
        assert(r.error && r.fields.empty());
    }
}
}

int main() {
    probeAndRead();
    decodeEveryRawWord();
    editAndFeedback();
    editText();
    userEntry();
    enableCheckbox();
    std::cout << "TRX50 load-line simulation passed\n";
}
