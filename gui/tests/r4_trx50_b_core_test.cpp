// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "tr5_loadline.h"
#include <algorithm>
#include <cassert>
#include <iostream>
#include <string>

using namespace octool::core;

namespace {
const char rails[] = R"("ec_selector0":[1,2,1,0,7],"ec_selectors":{"1":[0,10,2,0,1],"2":[0,39,1,255,255],"3":[0,1,1,0,2],"4":[1,0,3]},"smb_22":{"1":129,"2":130},)";
const char prior[] = R"("prior_display":{"d1_5":"old CLK1","d1_6":"old CLK0","label_8":"old Vcore0","label_20":"old LL0","label_27":"old LL1","checkBox":"false"})";
const char trxDmi[] = "Pro WS TRX50-SAGE WIFI";
const char wrxDmi[] = "Pro WS WRX90E-SAGE SE";
unsigned cases = 0;

struct Capture {
    std::string board, dmi;
    unsigned vendor = 0x1022, probe = 0;
    std::string action = "loadline-apply";
    std::string devices = R"([{"raw":51340},{"raw":51253,"accepts_write":false}])";
    std::string extra, fullExtra;
    bool d2 = false;
    unsigned enable = 8;
    explicit Capture(bool wrx) : board(wrx ? "wrx90e" : "trx50"), dmi(wrx ? wrxDmi : trxDmi) {}
    std::string json() const {
        return "{\"schema\":1,\"board\":\"" + board + "\",\"pci_vendor\":" + std::to_string(vendor) +
            ",\"dmi_product\":\"" + dmi + "\",\"action\":\"" + action + "\",\"inputs\":{" +
            "\"probe_status\":" + std::to_string(probe) + ",\"devices\":" + devices +
            ",\"vcore0\":\"2\",\"vcore1\":\"7\"," + rails +
            "\"enable_ec\":{\"58\":170,\"5c\":255,\"59\":187,\"5d\":" + std::to_string(enable) + "}," +
            extra + "\"full_refresh\":{\"fd1\":[16,0,0,0,99],\"fd0\":[16,0,0,0,49],\"responds_at_d2\":" +
            (d2 ? "true" : "false") + "," + fullExtra + prior + "}}}";
    }
};

const BoardPanelField &field(const BoardPanelResult &r, const std::string &control) {
    auto it = std::find_if(r.fields.begin(), r.fields.end(),
        [&](const BoardPanelField &f) { return f.control == control; });
    assert(it != r.fields.end());
    return *it;
}

void normal(bool wrx) {
    Capture c(wrx);
    c.vendor = wrx ? 0x1002 : 0x1022;
    c.enable = wrx ? 0x80 : 0x08;
    for (unsigned probe : {0xa0u, 0x81u}) {
        c.probe = probe;
        c.d2 = probe != 0xa0;
        const std::string first = probe == 0xa0 ? "0xac" : "0x88";
        const std::string second = probe == 0xa0 ? "0xb0" : "0xa0";
        const auto r = decodeBoardPanelCapture(c.json());
        assert(!r.error && r.fields.size() == 20 && r.panel == "tr5_mb2");
        assert(r.fields[0].control == "lineEdit_8" && r.fields[0].raw == first + "[0x28]=0xc8c3");
        assert(r.fields[0].display == "Accepted by simulation");
        assert(r.fields[1].control == "lineEdit_13" && r.fields[1].raw == second + "[0x28]=0xc81c");
        assert(r.fields[1].display == "Rejected by simulation");
        assert(r.fields[2].control == "pushButton_2" && r.fields[2].display == "Applied!");
        assert(r.fields[3].control == "d1_5" && r.fields[3].display == "100");
        assert(r.fields[4].control == "d1_6" && r.fields[4].display == "200");
        assert(r.fields[4].visible == c.d2);
        assert(field(r, "label_8").display == "1535" && field(r, "label_35").display == "2400");
        assert(field(r, "label_20").raw == first + "[0x28]=0xc8c3" && field(r, "label_20").display == "2");
        assert(field(r, "label_27").raw == second + "[0x28]=0xc835" && field(r, "label_27").display == "6");
        assert(r.fields.back().control == "checkBox" && r.firstEnableReadback == (wrx ? 0 : 1));
        assert(r.vcore0Input == "2" && r.vcore1Input == "7");
        ++cases;
    }
    const auto empty = simulateBoardLoadlineEdit(c.json(), "", "");
    assert(!empty.error && empty.fields.size() == 18 && empty.fields.front().control == "pushButton_2");
    assert(field(empty, "label_20").display == "4" && field(empty, "label_27").display == "6");
    ++cases;
    const auto secondOnly = simulateBoardLoadlineEdit(c.json(), "", "7");
    assert(!secondOnly.error && secondOnly.fields.size() == 19 && secondOnly.fields[0].control == "lineEdit_13");
    assert(secondOnly.fields[1].control == "pushButton_2" && field(secondOnly, "label_27").display == "6");
    ++cases;
    c.action = "loadline-refresh";
    const auto refresh = decodeBoardPanelCapture(c.json());
    assert(!refresh.error && refresh.fields.size() == 17 && refresh.fields.front().control == "d1_5");
    assert(field(refresh, "label_20").display == "4");
    ++cases;
    const auto edit = simulateBoardLoadlineEdit(c.json(), "8", "");
    assert(!edit.error && edit.action == "loadline-apply" && edit.fields.size() == 19);
    assert(field(edit, "label_20").display == "8" && field(edit, "label_27").display == "6");
    ++cases;
    c.action = "loadline-apply";
    c.devices = R"([{"raw":51340,"accepts_write":false},{"raw":51253,"accepts_write":false}])";
    const auto rejected = decodeBoardPanelCapture(c.json());
    assert(!rejected.error && rejected.fields[2].display == "Applied!");
    assert(field(rejected, "label_20").display == "4" && field(rejected, "label_27").display == "6");
    ++cases;
}

void waitCases(bool wrx) {
    Capture c(wrx);
    c.probe = wrx ? 0x81 : 0xa0;
    struct Wait { const char *source; unsigned clocks; };
    const Wait waits[] = {
        {R"({"clock":"fd1","reg":231})", 0}, {R"({"clock":"fd0","reg":224})", 1},
        {R"({"selector":3,"reg":9})", 2}, {R"({"address":34,"reg":2})", 2},
        {wrx ? R"({"address":136,"reg":40})" : R"({"address":172,"reg":40})", 2},
        {wrx ? R"({"address":160,"reg":40})" : R"({"address":176,"reg":40})", 2}
    };
    for (const auto &wait : waits) {
        c.fullExtra = std::string("\"wait\":") + wait.source + ",";
        const auto r = decodeBoardPanelCapture(c.json());
        assert(!r.error && r.firstEnableReadback == -1);
        assert(r.fields[2].display == "Applied!" && r.fields.back().display == "Waiting for data");
        assert(field(r, "d1_5").display == (wait.clocks >= 1 ? "100" : "old CLK1"));
        assert(field(r, "d1_6").display == (wait.clocks == 2 ? "200" : "old CLK0"));
        assert(!field(r, "d1_6").visible);
        assert(field(r, "label_8").raw == "Previous display" && field(r, "label_20").display == "old LL0");
        assert(field(r, "label_27").display == "old LL1" && field(r, "checkBox").display == "false");
        ++cases;
    }
    c.fullExtra.clear();
    c.extra = R"("enable_wait":{"phase":"refresh","reg":93},)";
    const auto r = decodeBoardPanelCapture(c.json());
    assert(!r.error && r.firstEnableReadback == -1 && r.fields.back().control == "checkBox");
    assert(r.fields.back().display == "Waiting for data");
    assert(field(r, "checkBox").raw == "Previous display");
    assert(field(r, "label_20").display == "2" && field(r, "label_27").display == "6");
    ++cases;
    c.extra.clear();
    c.devices = R"([{"raw":51340},{"raw":51253,"readable":false}])";
    c.fullExtra = R"("wait":{"clock":"fd0","reg":224},)";
    const auto early = decodeBoardPanelCapture(c.json());
    assert(!early.error && field(early, "d1_5").display == "100" && field(early, "label_20").raw == "Previous display");
    ++cases;
    c.fullExtra.clear();
    const auto missing = decodeBoardPanelCapture(c.json());
    assert(missing.error && missing.fields.empty() && missing.vcore0Input.empty());
    ++cases;
}

void invalid(Capture c) {
    const auto result = decodeBoardPanelCapture(c.json());
    assert(result.error && result.fields.empty() && result.firstEnableReadback == -1);
    assert(result.vcore0Input.empty() && result.vcore1Input.empty());
    ++cases;
}

void invalidCaptures(bool wrx) {
    Capture c(wrx);
    const auto dmi = c.dmi;
    c.dmi = wrx ? trxDmi : wrxDmi;
    invalid(c);
    c.dmi = dmi;
    c.vendor = 0x8086;
    invalid(c);
    c.vendor = 0x1022;
    c.fullExtra = R"("devices":[{"raw":51340},{"raw":51253}],)";
    invalid(c);
    c.fullExtra = R"("probe_status":0,)";
    invalid(c);
    c.fullExtra.clear();
    c.extra = R"("enable_wait":{"phase":"apply","reg":93},)";
    invalid(c);
    c.extra.clear();
    c.devices = R"([{"raw":51340}])";
    invalid(c);
}

void writeBoundary() {
    Tr5LoadlineSimulation device(Tr5Board::Trx50, 0, {{Tr5LoadlineDevice(0xc88c), Tr5LoadlineDevice(0xc835, true, false)}});
    const auto sent = device.writeEdits("2", "7");
    assert(sent.supported && sent.appliedNotice && sent.transfers.size() == 8);
    for (const auto &op : sent.transfers) assert(op.kind != Tr5LoadlineOp::ReadWord);
    assert(sent.transfers[2].address == 0xac && sent.transfers[2].completed);
    assert(sent.transfers[6].address == 0xb0 && !sent.transfers[6].completed);
    const auto read = device.refresh(0xb0);
    assert(read.pendingAddress == 0xb0 && read.transfers.size() == 6);
    assert(read.readings[0].available && read.readings[0].rawWord == 0xc8c3 && !read.readings[1].available);
    ++cases;
}
}

int main() {
    for (bool wrx : {false, true}) {
        normal(wrx);
        waitCases(wrx);
        invalidCaptures(wrx);
    }
    writeBoundary();
    std::cout << cases << " TR5 second-Apply / whole-panel simulation cases passed\n";
}
