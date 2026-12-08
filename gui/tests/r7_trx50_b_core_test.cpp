// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <stdexcept>

using namespace octool::core;
namespace {
using Edits = std::map<std::string, std::string>;
unsigned accepted = 0, rejected = 0;

void expect(bool value, const std::string &what) {
    if (!value) throw std::runtime_error(what);
}

std::string fixture(const char *name) {
    const std::string source = __FILE__;
    const auto dir = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream in(dir + "../../analysis/fixtures/r7-trx50-b-fallback-first-" + name + ".json", std::ios::binary);
    expect(in.good(), "Missing TR5 first Apply fixture");
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string change(std::string original, const std::string &from, const std::string &to) {
    const auto offset = original.find(from);
    expect(offset != std::string::npos, "Missing test input " + from);
    original.replace(offset, from.size(), to);
    return original;
}

const BoardPanelField &field(const BoardPanelResult &out, const std::string &id) {
    for (const auto &f : out.fields) if (f.control == id) return f;
    throw std::runtime_error("Missing TR5 result " + id);
}

BoardPanelResult opened(const std::string &capture, const Edits *edits = nullptr) {
    auto out = edits ? simulateBoardPanelEdit(capture, *edits) : decodeBoardPanelCapture(capture);
    expect(out.error == 0 && out.panel == "tr5_mb", out.detail);
    std::set<std::string> ids;
    for (const auto &f : out.fields) expect(ids.insert(f.control).second, "Duplicate " + f.control);
    expect(out.panelTextEdits.size() == 13, "Expected twelve edits and Enable");
    ++accepted;
    return out;
}

void invalid(const std::string &capture, const Edits *edits = nullptr) {
    const auto out = edits ? simulateBoardPanelEdit(capture, *edits) : decodeBoardPanelCapture(capture);
    expect(out.error != 0 && out.fields.empty() && out.panelTextEdits.empty() && !out.tmcState.available,
           "Malformed first Apply capture accepted or partially published");
    ++rejected;
}

void sample(const std::string &capture) {
    const auto out = opened(capture);
    const Edits expected{{"translated_label_49", "Core1 Offset"}, {"opening_label_49", "-10"}, {"label_48", "TMC"},
        {"opening_label_8", "750"}, {"opening_label_9", "751"}, {"opening_label_42", "0"}, {"opening_label_25", "1005"},
        {"opening_d1_6", "100"}, {"opening_checkBox", "false"}, {"pushButton", "Applied!"}, {"d1_5", "100"},
        {"d1_6", "125"}, {"label_8", "0"}, {"label_9", "0"}, {"label_10", "1300"}, {"label_11", "1790"},
        {"label_12", "975"}, {"label_14", "1000"}, {"label_25", "995"}, {"label_35", "2400"},
        {"label_40", "-5"}, {"label_42", "15"}, {"label_47", "25"}, {"label_49", "-15"},
        {"requested_checkBox", "true"}, {"checkBox", "false"}, {"request_lineEdit_22", "15"}, {"tmc_stored_word", "396"}};
    for (const auto &entry : expected) expect(field(out, entry.first).display == entry.second, entry.first);
    expect(field(out, "request_lineEdit_22").raw == "third-parent VRM_PARENT::wr_offset" &&
           field(out, "label_47").raw == "third-parent VRM_PARENT::rd_offset2 = 25",
           "Wrong 6c Misc Offset helpers");
    expect(!field(out, "d1_6").visible && !field(out, "opening_d1_6").visible && !field(out, "label_45").visible &&
           field(out, "d1_5").visible && field(out, "label_44").visible, "Clock visibility during both publications");
    expect(out.tmcState.initialWord == 384 && out.tmcState.requested && out.tmcState.storedWord == 396 &&
           out.tmcState.highAccepted && out.tmcState.lowAccepted, "TMC word did not survive the refresh");
    expect(out.firstEnableReadback == 0 && field(out, "checkBox").raw == "160", "Independent checkbox sample");
    expect(out.panelTextEdits[11].control == "lineEdit_23" && out.panelTextEdits[11].label == "-15" &&
           out.panelTextEdits[12].control == "checkBox" && out.panelTextEdits[12].maximumIndex == 1,
           "Wrong visible Core1 caption or checkbox editor");
    expect(&field(out, "request_lineEdit_22") < &field(out, "pushButton") &&
           &field(out, "pushButton") < &field(out, "d1_5") && &field(out, "d1_5") < &field(out, "d1_6") &&
           &field(out, "d1_6") < &field(out, "label_11") && &field(out, "label_49") < &field(out, "checkBox"),
           "Modal and refresh publication order");
}

void gates(const std::string &capture, bool sixC) {
    const auto base = opened(capture);
    Edits clear;
    for (const auto &entry : base.panelTextEdits) clear[entry.control] = entry.maximumIndex < 0 ? "" : "0";
    const char *offsets[] = {"lineEdit_20","lineEdit_21","lineEdit_22","lineEdit_23"};
    const char *writers[] = {"primary-parent VRM_PARENT::wr_offset",
        sixC ? "vrm1928 vrm1928::wr_offset2" : "primary-parent VRM_PARENT::wr_offset2",
        sixC ? "third-parent VRM_PARENT::wr_offset" : "secondary-parent VRM_PARENT::wr_offset2",
        "secondary-parent VRM_PARENT::wr_offset"};
    for (const std::string voltage : {"lineEdit","lineEdit_2","lineEdit_3","lineEdit_5"}) {
        for (unsigned i = 0; i < 4; ++i) {
            Edits edits = clear;
            edits[voltage] = "1000";
            edits[offsets[i]] = " -015 ";
            const auto result = opened(capture, &edits);
            const std::string blocker = i == 0 ? "lineEdit" : "lineEdit_2";
            const std::string request = "request_" + std::string(offsets[i]);
            const auto &offset = field(result, request);
            expect(offset.display == "-15" && offset.raw == (voltage == blocker ? "blocked by " + blocker : writers[i]),
                   "Offset guard or helper " + voltage + " " + offsets[i]);
        }
    }
}

void checkbox(const std::string &parent) {
    const auto base = opened(parent);
    expect(field(base, "d1_6").visible && field(base, "label_45").visible &&
           field(base, "label_47").raw == "secondary-parent VRM_PARENT::rd_offset2 = 20",
           "6c absent reader or visibility");
    for (unsigned old : {0u, 8u, 165u, 255u}) {
        for (const std::string choice : {"0", "1"}) {
            const auto capture = change(parent, "\"5d\": 60", "\"5d\": " + std::to_string(old));
            const Edits edit{{"checkBox", choice}};
            const auto out = opened(capture, &edit);
            const bool checked = choice == "1";
            expect(out.firstEnableReadback == (checked ? 1 : 0) &&
                   field(out, "checkBox").raw == std::to_string(checked ? old | 8u : old & 0xf7u),
                   "Missing independent byte did not fall back to stored Enable");
            const std::string names[] = {"Enable 5c", "Enable 58", "Enable 5d", "Enable 59"};
            for (unsigned i = 0; i < 4; ++i)
                expect(field(out, "io_" + std::to_string(i)).label == names[i], "Enable read order");
            expect(field(out, "io_4").label == (checked ? "Enable 58" : "Enable 59"), "Enable write order");
        }
    }
}

void voltageCutoffs(const std::string &capture) {
    for (unsigned mv : {750u, 751u, 2299u, 2300u}) {
        for (int offset : {-5, 0}) {
            auto trial = change(capture, "\"vcore0\": 2300", "\"vcore0\": " + std::to_string(mv));
            trial = change(trial, "\"vsoc\": 750", "\"vsoc\": " + std::to_string(mv));
            trial = change(trial, "\"core0\": -5", "\"core0\": " + std::to_string(offset));
            trial = change(trial, "\"soc\": 15", "\"soc\": " + std::to_string(offset));
            const auto result = opened(trial);
            const bool selected = (mv >= 751 && mv <= 2299) || offset == 0;
            for (const auto *label : {"label_8", "label_9"})
                expect(field(result, label).display == (selected ? std::to_string(mv) : "0"), "Absolute voltage cutoff");
            for (const auto *label : {"label_40", "label_42"})
                expect(field(result, label).display == (selected ? "0" : std::to_string(offset)), "Offset cutoff");
        }
    }
}

void malformed(const std::string &capture) {
    for (const auto &edit : Edits{{"\"source\": \"linux\"", "\"source\": \"windows\""},
            {"trx50-SAGE", "TRX50-SAGE"}, {"4130", "32902"}, {"\"tr5_bdf\": 262", "\"tr5_bdf\": -1"},
            {"\"shimada\": false", "\"shimada\": 0"}, {"\"probe_6c\": true", "\"probe_6c\": 1"},
            {"\"responds_at_d2\": false", "\"responds_at_d2\": 0"}, {"0, 0, 0, 0, 100", "0, 0, 0, 100"},
            {"\"tmc_word\": 384", "\"tmc_word\": 65536"}, {"\"c1v0\": 1,", "\"c1v0\": -1,"},
            {"\"enable_byte\": 160", "\"enable_byte\": 256"}, {"\"vsoc\": 750", "\"vsoc\": 750.1"},
            {"\"core1\": -15", "\"core1\": -2147483649"}, {"\"soc\": 15", "\"soc\": 2147483648"},
            {"\"mc\": 1000", "\"extra\": 0, \"mc\": 1000"}, {"\"lineEdit_4\": \"1789\"", "\"lineEdit_4\": 1789"},
            {"\"lineEdit_22\": \"+15\"", "\"absent\": \"+15\"" }, {"\"checked\": true", "\"checked\": 1"}})
        invalid(change(capture, edit.first, edit.second));
    const Edits unknown{{"d1_6","103"}}, invalidChoice{{"checkBox","2"}}, oversized{{"lineEdit",std::string(65537, '0')}};
    invalid(capture, &unknown);
    invalid(capture, &invalidChoice);
    invalid(capture, &oversized);
}

// Batch output for comparing independent normal ELF samples with the registered public decoder.
int batch() {
    std::string json;
    while (std::getline(std::cin, json)) {
        const auto out = decodeBoardPanelCapture(json);
        std::cout << out.error << '\t' << out.fields.size() << '\t' << out.panelTextEdits.size() << '\t'
                  << out.tmcState.storedWord << '\n';
        for (const auto &f : out.fields)
            std::cout << f.control << '\t' << f.label << '\t' << f.raw << '\t' << f.display << '\t' << f.visible << '\n';
        for (const auto &e : out.panelTextEdits)
            std::cout << e.control << '\t' << e.label << '\t' << e.value << '\t' << e.minimumIndex << '\t' << e.maximumIndex << '\n';
    }
    return 0;
}
}

int main(int argc, char **argv) {
    if (argc == 2 && std::string(argv[1]) == "--batch") return batch();
    const auto capture = fixture("apply"), parent = fixture("parent");
    sample(capture);
    gates(capture, true);
    gates(parent, false);
    checkbox(parent);
    voltageCutoffs(capture);
    malformed(capture);
    std::cout << accepted << " first Apply and " << rejected << " rejected public captures\n";
}
