// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "tr5_loadline.h"
#include "tr5_first_apply.h"
#include "tr5_first_enable.h"
#include "tr5_full_refresh.h"
#include "bounded_json.h"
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
            const std::uint8_t a = (status % 32 == 0) ? 0xac : 0x88;
            const std::uint8_t b = (status % 32 == 0) ? 0xb0 : 0xa0;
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

void expectEnableTransfer(const Tr5FirstApplyBus &bus, std::size_t index, bool write,
                          unsigned reg, unsigned value, bool accepted = true) {
    const auto &op = bus.transfers.at(index);
    assert(op.write == write && op.bank == 2 && op.reg == reg && op.value == value);
    assert(op.accepted == accepted);
}

void firstApplyEnableMasks() {
    // Independent sweep of the original 0x9ceef0..0x9cf0d1 read/modify/write
    // instructions. Exercise each possible byte in both preserved registers.
    for (unsigned byte = 0; byte < 256; ++byte) {
        const auto old5c = static_cast<std::uint8_t>(255 - byte);
        const auto old5d = static_cast<std::uint8_t>(byte);
        const auto old58 = static_cast<std::uint8_t>(byte ^ 0x72);
        const auto old59 = static_cast<std::uint8_t>(byte ^ 0x9d);
        for (bool checked : {false, true}) {
            for (bool accepts : {false, true}) {
                Tr5FirstApplyBus bus({{1, 2, 1, 0, 7}}, {{old58, old5c, old59, old5d}}, accepts);
                applyTr5FirstEnable(bus, checked);
                assert(bus.transfers.size() == (checked ? 8u : 6u));
                expectEnableTransfer(bus, 0, false, 0x5c, old5c);
                expectEnableTransfer(bus, 1, false, 0x58, old58);
                expectEnableTransfer(bus, 2, false, 0x5d, old5d);
                expectEnableTransfer(bus, 3, false, 0x59, old59);
                const auto request5c = old5c & 0xfdu;
                const auto request5d = checked ? old5d | 8u : old5d & 0xf7u;
                std::size_t n = 4;
                if (checked) {
                    expectEnableTransfer(bus, n++, true, 0x58, 2, accepts);
                    expectEnableTransfer(bus, n++, true, 0x5c, request5c, accepts);
                }
                expectEnableTransfer(bus, n++, true, 0x59, 8, accepts);
                expectEnableTransfer(bus, n, true, 0x5d, request5d, accepts);
                assert(bus.read(2, 0x5d) == (accepts ? request5d : old5d));
                assert(bus.read(2, 0x59) == (accepts ? 8 : old59));
                assert(bus.read(2, 0x5c) == (accepts && checked ? request5c : old5c));
                assert(bus.read(2, 0x58) == (accepts && checked ? 2 : old58));
            }
        }
    }
}

void firstApplyNoticeAndReadback() {
    for (bool checked : {false, true}) {
        for (bool accepts : {false, true}) {
            const auto old5d = static_cast<std::uint8_t>(checked ? 0xf7 : 0xff);
            Tr5FirstApplyBus bus({{1, 2, 1, 0, 7}}, {{0xaa, 0xff, 0xbb, old5d}}, accepts);
            const auto run = runTr5FirstApply(bus, "", "", checked);
            const auto lastWrite = run.noticeAfter - 1;
            expectEnableTransfer(bus, lastWrite, true, 0x5d, checked ? 0xff : 0xf7, accepts);
            const auto actual = accepts ? (checked ? 0xffu : 0xf7u) : old5d;
            expectEnableTransfer(bus, bus.transfers.size() - 1, false, 0x5d, actual);
            assert(run.enableByte == actual && run.noticeAfter < bus.transfers.size());
            assert(run.rawVcore == 0x0102 && run.rawOffset == 7);
        }
    }
}

void firstApplyCapture() {
    const std::string inputs = R"({"ec_selector0":[1,2,1,0,7],"enable_ec":{"58":170,"5c":255,"59":187,"5d":247},"edits":{"lineEdit":"","lineEdit_20":""},"checked":true})";
    const auto source = capture("first-apply", inputs);
    const auto initial = decodeBoardPanelCapture(source);
    assert(!initial.error && initial.firstEdits.checked == 1 && !initial.fields.empty());
    assert(initial.fields.back().control == "checkBox" && initial.fields.back().display == "true");
    Tr5FirstEdits edits;
    edits.checked = 0;
    const auto unchecked = simulateBoardFirstEdit(source, edits);
    assert(!unchecked.error && unchecked.firstEdits.checked == 0 && !unchecked.fields.empty());
    assert(unchecked.fields.back().control == "checkBox" && unchecked.fields.back().display == "false");
    unsigned notices = 0;
    for (const auto &field : unchecked.fields) {
        if (field.control == "pushButton" && field.display == "Applied!") ++notices;
    }
    assert(notices == 1);
    // Independent reference case: refusing 5c and 59 leaves the later 5d write
    // eligible. The original does not abort the branch at either refused write.
    const std::string options = inputs.substr(0, inputs.size() - 1) + ",\"reject_enable_writes\":";
    const auto partial = decode("first-apply", options + "[92,89]}");
    assert(!partial.error && partial.fields.size() == 12);
    assert(partial.fields[4].display == "Accepted by simulation");
    assert(partial.fields[5].raw == "EC[bank=0x02 reg=0x5c]=0xfd" &&
           partial.fields[5].display == "Rejected by simulation");
    assert(partial.fields[6].raw == "EC[bank=0x02 reg=0x59]=0x08" &&
           partial.fields[6].display == "Rejected by simulation");
    assert(partial.fields[7].raw == "EC[bank=0x02 reg=0x5d]=0xff" &&
           partial.fields[7].display == "Accepted by simulation");
    assert(partial.fields[8].display == "Applied!" && partial.fields.back().display == "true");
    std::string missing58 = inputs;
    missing58.erase(missing58.find("\"58\":170,"), std::string("\"58\":170,").size());
    for (const auto &bad : {decode("first-apply", options + "[92,92]}"),
                            decode("first-apply", options + "[90]}"),
                            simulateBoardFirstEdit(capture("first-apply", missing58), edits),
                            simulateBoardFirstEdit(capture("enable-refresh", R"({"ec_5d_02":0})"), edits),
                            simulateBoardFirstEdit(capture("first-apply", inputs, wrx90eDmi), edits)}) {
        assert(bad.error && bad.fields.empty());
    }
}

std::string fullPageInputs() {
    return R"({"ec_selector0":[1,2,1,0,7],"ec_selectors":{"1":[0,10,2,0,1],"2":[0,39,1,255,255],"3":[0,1,1,0,2],"4":[1,0,3]},"smb_22":{"1":129,"2":130},"enable_ec":{"58":170,"5c":255,"59":187,"5d":247},"edits":{},"checked":true,"enable_readback":135,"full_refresh":{"responds_at_d2":false,"fd1":[16,0,0,0,99],"fd0":[16,0,0,0,49],"probe_status":160,"devices":[{"raw":51394},{"raw":51228}]}})";
}

void fullRefreshBinding() {
    const auto json = fullPageInputs();
    const auto fresh = decode("full-refresh", json);
    assert(!fresh.error && fresh.firstEnableReadback == 0 && fresh.fields.size() == 17);
    const std::array<const char *,17> names = {{
        "d1_5","d1_6","label_8","label_9","label_10","label_11","label_12","label_14","label_25",
        "label_35","label_40","label_42","label_47","label_48","label_20","label_27","checkBox"
    }};
    const std::array<const char *,17> displays = {{
        "100","200","1535","0","250","1780","440","1100","995","2400","35","5","10","327675","3","7","false"
    }};
    for (std::size_t i = 0; i < names.size(); ++i) {
        assert(fresh.fields[i].control == names[i] && fresh.fields[i].display == displays[i]);
        assert(fresh.fields[i].visible == (i != 1));
    }
    assert(fresh.fields[14].raw == "0xac[0x28]=0xc8c2" && fresh.fields[15].raw == "0xb0[0x28]=0xc81c");
    assert(fresh.fields.back().raw == "EC[bank=0x02 reg=0x5d]=0x87");
    const auto first = decode("first-apply", json);
    assert(!first.error && first.fields.size() == 26 && first.firstEdits.checked == 1);
    assert(first.fields[8].control == "pushButton" && first.fields[8].display == "Applied!");
    for (std::size_t i = 0; i < names.size(); ++i) assert(first.fields[i+9].control == names[i]);
    Tr5FirstEdits edits;
    edits.fields["lineEdit"] = "1250";
    const auto changed = simulateBoardFirstEdit(capture("first-apply", json), edits);
    assert(!changed.error && changed.fields.size() == 30);
    assert(changed.fields[15].control == "label_8" && changed.fields[15].display == "1250");
    const auto late = decode("full-refresh", json.substr(0, json.size() - 1) +
        R"(,"enable_wait":{"phase":"refresh","reg":93}})");
    assert(!late.error && late.firstEnableReadback == -1 && late.fields.size() == 17);
    for (std::size_t i = 0; i < 16; ++i) assert(late.fields[i].display == displays[i]);
    assert(late.fields.back().control == "checkBox" && late.fields.back().label == "Pending EC read");
}

void fullRefreshWaiting() {
    const auto base = fullPageInputs();
    const auto withOptions = [&](const std::string &extra) {
        return base.substr(0, base.size() - 2) + ',' + extra + "}}";
    };
    const std::string wait = R"("wait":{"selector":2,"reg":8})";
    const auto pending = decode("first-apply", withOptions(wait));
    assert(!pending.error && pending.firstEnableReadback == -1 && pending.fields.size() == 12);
    assert(pending.fields[8].display == "Applied!" && pending.fields[9].control == "d1_5");
    assert(pending.fields[10].control == "d1_6" && pending.fields[11].label == "Pending EC read");
    const auto retained = decode("full-refresh", withOptions(wait +
        R"(,"prior_display":{"d1_5":"old clock","label_8":"899","checkBox":"true"})"));
    assert(!retained.error && retained.fields.size() == 5 && retained.firstEnableReadback == -1);
    assert(retained.fields[0].display == "100" && retained.fields[2].control == "label_8" &&
           retained.fields[2].raw == "Previous display" && retained.fields[2].display == "899");
    assert(retained.fields[3].control == "checkBox" && retained.fields[3].display == "true");
    const auto userCheck = decode("first-apply", withOptions(wait + R"(,"prior_display":{"checkBox":"false"})"));
    assert(!userCheck.error && userCheck.firstEnableReadback == -1);
    assert(userCheck.fields[11].control == "checkBox" && userCheck.fields[11].display == "true");
    struct SmbStop { const char *wait; unsigned updated; const char *raw; };
    const SmbStop stops[] = {
        {R"("wait":{"clock":"fd1","reg":231})", 0, "SMB[0xd2 cmd=0xe7]"},
        {R"("wait":{"clock":"fd0","reg":224})", 1, "SMB[0xd2 cmd=0xe0]"},
        {R"("wait":{"address":34,"reg":1})", 2, "SMB[0x22 cmd=0x01]"},
        {R"("wait":{"address":34,"reg":2})", 2, "SMB[0x22 cmd=0x02]"},
        {R"("wait":{"address":172,"reg":40})", 2, "SMB[0xac cmd=0x28]"},
        {R"("wait":{"address":176,"reg":40})", 2, "SMB[0xb0 cmd=0x28]"}
    };
    for (const auto &stop : stops) {
        const auto stopped = decode("full-refresh", withOptions(stop.wait));
        assert(!stopped.error && stopped.fields.size() == stop.updated + 1 && stopped.firstEnableReadback == -1);
        assert(stopped.fields.back().label == "Pending SMB read" && stopped.fields.back().raw == stop.raw);
        if (stop.updated > 0) assert(stopped.fields[0].display == "100");
        if (stop.updated > 1) assert(stopped.fields[1].display == "200" && !stopped.fields[1].visible);
    }
    const auto clockWait = decode("full-refresh", withOptions(std::string(stops[1].wait) +
        R"(,"prior_display":{"d1_6":"48","label_8":"1230","checkBox":"true"})"));
    assert(!clockWait.error && clockWait.fields.size() == 5 && clockWait.fields[0].display == "100");
    assert(clockWait.fields[1].display == "48" && !clockWait.fields[1].visible &&
           clockWait.fields[1].raw == "Previous display");
    assert(clockWait.fields[2].display == "1230" && clockWait.fields[3].display == "true");
    // At an unready selector 2, no later bus read, label update or checkbox read can occur.
    const auto inputs = capture_json::Parser(withOptions(wait)).parse();
    auto bus = makeTr5RefreshBus(inputs);
    BoardPanelResult result;
    result.dmiProduct = trx50Dmi;
    result.pciVendor = 0x1022;
    appendTr5FullRefresh(inputs, bus, result);
    assert(bus.transfers.size() == 14 && bus.transfers.back().bank == 4 && bus.transfers.back().reg == 7);
    std::string missing = base;
    missing.erase(missing.find("\"4\":[1,0,3]") - 1, std::string(",\"4\":[1,0,3]").size());
    std::string unknownWord = base;
    unknownWord.replace(unknownWord.find("\"raw\":51228"),std::string("\"raw\":51228").size(),
                        "\"raw\":51228,\"readable\":false");
    for (const auto &bad : {decode("full-refresh", missing), decode("full-refresh", base, wrx90eDmi),
                            decode("full-refresh", unknownWord),
                            decode("full-refresh", withOptions(R"("wait":{"selector":4,"reg":10})")),
                            decode("full-refresh", withOptions(R"("wait":{"address":136,"reg":40})")),
                            decode("full-refresh", withOptions(R"("wait":{"clock":"fd1","reg":224})")),
                            decode("full-refresh", withOptions(R"("wait":{"address":34,"reg":3})")),
                            decode("full-refresh", withOptions(R"("prior_display":{"checkBox":1})"))})
        assert(bad.error && bad.fields.empty());
}
}

int main() {
    probeAndRead();
    decodeEveryRawWord();
    editAndFeedback();
    editText();
    userEntry();
    enableCheckbox();
    firstApplyEnableMasks();
    firstApplyNoticeAndReadback();
    firstApplyCapture();
    fullRefreshBinding();
    fullRefreshWaiting();
    std::cout << "TRX50 load-line, first Apply and full refresh simulations passed\n";
}
