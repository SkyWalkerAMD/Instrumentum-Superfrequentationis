// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r5_trx50_a.h"
#include <cassert>
#include <iostream>

using namespace octool::core;
using capture_json::Json;

namespace {
unsigned scenarios = 0;

Json capture() {
    return capture_json::Parser(R"({
        "source":"linux","tr5_bdf":256,"shimada":false,"d2_status":128,
        "edits":{"d1_5":"125","d1_6":"160"},"strap":1,"scratch":["0x4d430001","0x42430002"],
        "pages":[{"page":0,"fd1":20,"fd0":40,"fraction":0},
                 {"page":1,"fd1":99,"fd0":49,"fraction":268435456}],
        "fch":{"08":17,"10":"0xa4a50f0f","40":4672},"refresh_after_apply":true
    })").parse();
}

Json atom(const std::string &json) { return capture_json::Parser(json).parse(); }
Json quoted(const std::string &s) { return atom("\"" + s + "\""); }

BoardPanelResult run(const Json &inputs, bool apply = true, std::uint16_t vendor = 0x1022,
                     const std::string &dmi = "Pro WS trx50-SAGE WIFI",
                     const std::map<std::string, std::string> *overrides = nullptr) {
    ++scenarios;
    BoardPanelResult result;
    result.board = "tr5";
    result.action = apply ? "manual-bclk-apply" : "manual-bclk-refresh";
    result.pciVendor = vendor;
    result.dmiProduct = dmi;
    decodeTr5ManualClock(inputs, result, overrides);
    return result;
}

const BoardPanelField *find(const BoardPanelResult &r, const std::string &control) {
    for (const auto &f : r.fields) if (f.control == control) return &f;
    return nullptr;
}
const BoardPanelField &field(const BoardPanelResult &r, const std::string &control) {
    const auto *f = find(r, control);
    assert(f);
    return *f;
}

void routeCases() {
    for (bool windows : {false, true}) for (auto vendor : {0x1022u, 0x1002u, 0x8086u})
        for (bool supported : {false, true}) for (bool flag : {false, true})
            for (const char *name : {"TRX50", "WRX90E / TRX50", "TrX50"}) {
                auto c = capture();
                c.members["source"] = quoted(windows ? "windows" : "linux");
                c.members["tr5_bdf"] = atom(supported ? "256" : "-1");
                c.members["shimada"] = atom(flag ? "true" : "false");
                c.members["root_device_id"] = atom(supported ? "5284" : "5283");
                c.members["tr5_menu_flag"] = atom(flag ? "4294967295" : "0");
                const bool reach = vendor != 0x8086 && std::string(name) == "TrX50" &&
                                   (flag || (supported && (!windows || vendor == 0x1022)));
                try {
                    const auto r = run(c, true, static_cast<std::uint16_t>(vendor), name);
                    assert(reach && r.panel == "tr5_mb" && field(r,"pushButton_7").display == "Returned");
                } catch (const std::invalid_argument &) { assert(!reach); }
            }
}

void deviceCases() {
    for (unsigned mask = 0; mask != 4; ++mask) for (bool refresh : {false, true}) {
        auto c = capture();
        auto blocked = atom("[]");
        if (mask & 1u) blocked.items.push_back(quoted("write-fd1/block"));
        if (mask & 2u) blocked.items.push_back(quoted("write-fd0/block"));
        c.members["refused"] = blocked;
        c.members["refresh_after_apply"] = atom(refresh ? "true" : "false");
        const auto r = run(c);
        assert(r.panelTextEdits.size() == 2);
        assert(field(r,"write-fd1").raw == "5000000000000000" && field(r,"write-fd0").raw == "3e00000000000008");
        assert(field(r,"scratch0").display == "0x4d4330d4" && field(r,"scratch1").display == "0x42433e80");
        assert(field(r,"write-fd1").display == (mask & 1u ? "Rejected" : "Accepted"));
        assert(field(r,"write-fd0").display == (mask & 2u ? "Rejected" : "Accepted"));
        const std::array<const char *,4> clk1{{"124.224","100.503","123.457","100"}};
        assert(field(r,"d1_5").display == (refresh ? clk1[mask] : "125"));
        assert(field(r,"d1_6").display == (refresh ? (mask & 2u ? "200" : "160") : "160"));
    }
    const std::array<const char *,9> waits{{"pre-fd1/select","pre-fd1/e4","write-fd1/select","write-fd1/block",
        "write-fd0/select","write-fd0/block","refresh-fd1/e5","refresh-fd0/select","refresh-fd0/e0"}};
    for (const auto *wait : waits) {
        auto c = capture();
        c.members["wait"] = quoted(wait);
        const auto r = run(c);
        const std::string stage(wait);
        assert(field(r,"clock_wait").raw == wait);
        assert(field(r,"pushButton_7").display == (stage.find("refresh") == 0 ? "Returned" : "Waiting"));
        assert(field(r,"d1_5").display == (stage.find("refresh-fd0") == 0 ? "124.224" : "125"));
        assert(field(r,"d1_6").display == "160");
    }
    auto shortInput = capture();
    shortInput.members["wait"] = quoted("pre-fd1/e7");
    for (const auto *unused : {"pages", "strap", "scratch"}) shortInput.members.erase(unused);
    const auto early = run(shortInput);
    assert(field(early,"pushButton_7").display == "Waiting" && !find(early, "scratch0"));
    for (bool windows : {false,true}) {
        auto c = capture();
        c.members["source"] = quoted(windows ? "windows" : "linux");
        c.members["root_device_id"] = atom("5284");
        c.members["edits"].members["d1_5"] = quoted("6.25e-7");
        c.members["edits"].members["d1_6"] = quoted("6.25e-7");
        const auto r = run(c);
        assert(field(r,"write-fd1").raw == (windows ? "0000000000000000" : "0000000000feffff"));
        assert(field(r,"fd1_fraction_page_1").display == (windows ? "0x00000000" : "0xfffffe00"));
        assert(field(r,"d1_5").display == (windows ? "inf" : "625"));
        c.members["edits"].members["d1_5"] = quoted("2622.5");
        assert(field(run(c),"scratch0").display == "0x4d47006a");
    }
    auto c = capture();
    c.members["refused"] = atom(R"(["pre-fd1/select","write-fd1/select","refresh-fd1/select"])");
    c.members["edits"].members["d1_6"] = quoted("");
    const auto r = run(c);
    assert(!find(r,"write-fd0") && field(r,"d1_5").display == "125");
    c.members["refresh_after_apply"] = atom("false");
    c.members.erase("scratch");
    c.members.erase("strap");
    assert(field(run(c, false), "d1_5").display == "500");
}

void fchCases() {
    for (unsigned mask = 0; mask != 256; ++mask) {
        auto c = capture();
        c.members["d2_status"] = atom("1");
        c.members["edits"].members["d1_5"] = quoted("125.75");
        auto refused = atom("[]");
        for (unsigned i = 0; i < 8; ++i) if (mask & (1u << i)) refused.items.push_back(atom(std::to_string(i)));
        c.members["refused_mmio_writes"] = refused;
        const auto r = run(c);
        assert(r.panelTextEdits.size() == 1 && field(r, "d1_5").display == "100" && field(r, "d1_6").display == "200");
        assert(!field(r, "d1_6").visible && !find(r,"write-fd1"));
        assert(field(r,"fch_field_2").display == "0x00000019" && field(r,"fch_field_3").display == "0x0000000c");
        assert(field(r,"fch_08").display == (mask & 1u ? "0x00000011" : "0x00000010"));
        for (unsigned i = 0; i < 8; ++i)
            assert(field(r,"fch_write_"+std::to_string(i)).display == (mask & (1u << i) ? "Rejected" : "Accepted"));
    }
}

void invalidAndEdits() {
    auto c = capture();
    const std::map<std::string,std::string> changes{{"d1_6",""}};
    assert(!find(run(c,true,0x1022,"TrX50",&changes),"write-fd0"));
    c.members["d2_status"] = atom("1");
    try { run(c,true,0x1022,"TrX50",&changes); assert(false); } catch (const std::invalid_argument &) {}
    for (const char *key : {"source","d2_status","edits","pages","scratch","strap","tr5_bdf"}) {
        c = capture();
        c.members.erase(key);
        try { run(c); assert(false); } catch (const std::invalid_argument &) {}
    }
    for (const char *bad : {"[\"wrong\"]","[\"write-fd1/block\",\"write-fd1/block\"]","1"}) {
        c = capture();
        c.members["refused"] = atom(bad);
        try { run(c); assert(false); } catch (const std::invalid_argument &) {}
    }
    c = capture();
    c.members["wait"] = quoted("refresh-fd0/f0");
    try { run(c); assert(false); } catch (const std::invalid_argument &) {}
    c = capture();
    c.members["pages"].items.push_back(c.members["pages"].items.front());
    try { run(c); assert(false); } catch (const std::invalid_argument &) {}
}
}

int main() {
    routeCases();
    deviceCases();
    fchCases();
    invalidAndEdits();
    std::cout << scenarios << " fallback TR5 clock captures passed\n";
}
