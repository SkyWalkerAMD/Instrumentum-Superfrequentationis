// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <locale>
#include <sstream>
#include <stdexcept>

using namespace octool::core;
namespace {
using Edits = std::map<std::string, std::string>;
unsigned accepted = 0, rejected = 0;

void expect(bool condition, const std::string &message) {
    if (!condition) throw std::runtime_error(message);
}

std::string fixture(const std::string &name) {
    const std::string source = __FILE__;
    const auto dir = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream in(dir + "../../analysis/fixtures/r7-wrx90-b-" + name + ".json", std::ios::binary);
    expect(in.good(), "Missing WRX90E fixture " + name);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string byte(unsigned value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::uppercase << std::hex << std::setfill('0') << std::setw(2) << (value & 255u);
    return out.str();
}

std::string bytes(unsigned seed, unsigned count) {
    std::string text;
    for (unsigned i = 0; i < count; ++i) text += byte(seed + i);
    return text;
}

std::string oracle(unsigned newSeed, unsigned oldSeed, unsigned prefix) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setw(8) << "";
    for (unsigned i = 0; i < 16; ++i) out << std::setw(10) << byte(i);
    for (unsigned i = 0; i < 256; ++i) {
        if (i % 16 == 0) out << '\n' << std::left << std::setw(8) << byte(i) << std::right;
        out << std::setw(10) << ("0x" + byte(i + (i < prefix ? newSeed : oldSeed)));
    }
    return out.str() + '\n';
}

std::string replace(std::string text, const std::string &from, const std::string &to) {
    const auto pos = text.find(from);
    expect(pos != std::string::npos, "Missing test input fragment " + from);
    text.replace(pos, from.size(), to);
    return text;
}

const BoardPanelField &field(const BoardPanelResult &result, const std::string &name) {
    for (const auto &item : result.fields)
        if (item.control == name) return item;
    throw std::runtime_error("Missing output " + name);
}

BoardPanelResult valid(const std::string &json, const Edits *edits = nullptr) {
    const auto result = edits ? simulateBoardPanelEdit(json, *edits) : decodeBoardPanelCapture(json);
    expect(!result.error && result.panel == "rw_ecram", "Viewer failed: " + result.detail);
    expect(result.panelTextEdits.size() == 2 &&
           result.panelTextEdits[0].control == "lineEdit_3" && result.panelTextEdits[1].control == "lineEdit_2",
           "Missing captured Bank Hex / Value Hex editors");
    ++accepted;
    return result;
}

void invalid(const std::string &json, const Edits *edits = nullptr) {
    const auto result = edits ? simulateBoardPanelEdit(json, *edits) : decodeBoardPanelCapture(json);
    expect(result.error && result.fields.empty() && result.panelTextEdits.empty(),
           "Invalid viewer capture left a result or editors");
    ++rejected;
}

std::string capture(bool windows, unsigned length, bool armed) {
    const std::string input = R"({"schema":1,"board":"wrx90e","pci_vendor":4130,"dmi_product":"Pro WS WRX90E-SAGE SE","action":"ecram-bank-view","inputs":{)";
    const std::string page = R"("bank":"tmc-storage","pages":{"tmc-storage":")" + bytes(0xa7, length) + R"("},)";
    const std::string prior = R"("prior":{"lineEdit_2":"6A","first_value_armed":)" +
        std::string(armed ? "true" : "false") + R"(,"textBrowser":"prior grid","vertical":17,"horizontal":81})";
    const std::string read = windows ?
        R"("original_os":"windows","windows_sweep":{"bank":"tmc-storage","prefix":)" + std::to_string(length) +
        R"(,"previous_bank":"board-control","previous_hex":")" + bytes(0x56, 256) + R"("})" :
        R"("original_os":"linux","linux_cached_bank":"initial")";
    return input + page + prior + "," + read + "}}";
}

void checkRefresh(const BoardPanelResult &result, const std::string &grid, const std::string &value,
                  unsigned cells, bool seeded, bool armedAfter) {
    const bool published = cells == 256;
    expect(field(result, "grid_published").display == (published ? "true" : "false"), "Publication boundary");
    expect(field(result, "scan_bytes").display == std::to_string(cells), "Wrong number of viewer reads");
    expect(field(result, "lineEdit_2").display == value && result.panelTextEdits[1].value == value, "Value Hex");
    expect(field(result, "first_value_armed").display == (armedAfter ? "true" : "false"), "Value Hex flag");
    expect(field(result, "textBrowser").display == grid, "Grid text differs");
    expect(field(result, "textBrowser").raw == (published ? "QTextEdit::setText" : "Previous display"),
           "TextBrowser setter timing");
    expect(field(result, "vertical_scroll").display == "17" && field(result, "horizontal_scroll").display == "81",
           "Scrollbar positions");
    std::vector<std::string> observed, expected;
    for (const auto &item : result.fields)
        if (!item.raw.empty() && item.raw[0] == 'Q') observed.push_back(item.control);
    if (seeded) expected.push_back("lineEdit_2");
    if (published) {
        const std::vector<std::string> publication = {"vertical_saved", "horizontal_saved", "textBrowser",
                                                      "vertical_scroll", "horizontal_scroll", "processEvents"};
        expected.insert(expected.end(), publication.begin(), publication.end());
        expect(field(result, "processEvents").display == "0", "Wrong processEvents flags");
    }
    expect(observed == expected, "Wrong ordered widget calls");
}

void sweepBoundaries() {
    for (unsigned length = 0; length <= 256; ++length) {
        const bool armed = length % 2 == 0;
        const auto linuxResult = valid(capture(false, length, armed));
        const bool seeded = armed && length > 0;
        checkRefresh(linuxResult, length == 256 ? oracle(0xa7, 0, 256) : "prior grid",
                     seeded ? "A7" : "6A", length, seeded, armed && !seeded);
        expect(field(linuxResult, "selector_changed").display == "true", "Linux selector did not change");
        const auto windows = valid(capture(true, length, true));
        checkRefresh(windows, oracle(0xa7, 0x56, length), length ? "A7" : "56", 256, true, false);
        expect(field(windows, "producer_prefix").display == std::to_string(length), "Wrong worker progress");
    }
}

void fixtureEdits() {
    const auto linuxFull = fixture("linux-full"), pending = fixture("linux-pending"), split = fixture("windows-split");
    const auto initial = valid(linuxFull);
    expect(field(initial, "textBrowser").display == oracle(0x11, 0, 256) &&
           field(initial, "lineEdit_2").display == "11" && field(initial, "selector_changed").display == "false",
           "Initial Linux fixture");
    const Edits changeBank{{"lineEdit_3", "0X03"}, {"lineEdit_2", "existing edit"}};
    const auto changed = valid(linuxFull, &changeBank);
    expect(field(changed, "textBrowser").display == oracle(0xa7, 0, 256) &&
           field(changed, "lineEdit_3").display == "0X03" && field(changed, "lineEdit_2").display == "A7",
           "First byte did not seed the edited view");
    const Edits changeValue{{"lineEdit_2", "user edit"}};
    const auto oldGrid = valid(pending, &changeValue);
    expect(field(oldGrid, "textBrowser").display == oracle(0x11, 0, 256) &&
           field(oldGrid, "lineEdit_2").display == "user edit" && field(oldGrid, "grid_published").display == "false",
           "Pending scan replaced previous input");
    const auto mixed = valid(split);
    expect(field(mixed, "textBrowser").display == oracle(0xa7, 0x56, 110) && field(mixed, "lineEdit_2").display == "6A",
           "Windows split fixture");
    const Edits differentRequest{{"lineEdit_3", "02"}, {"lineEdit_2", "AB"}};
    const auto earlierSweep = valid(split, &differentRequest);
    expect(field(earlierSweep, "textBrowser").display == field(mixed, "textBrowser").display &&
           field(earlierSweep, "producer_bank").display == "tmc-storage" && field(earlierSweep, "lineEdit_2").display == "AB" &&
           field(earlierSweep, "lineEdit_3").raw == "board-control", "Request rewrote the observed Windows worker sweep");
    auto fullWindows = replace(capture(true, 256, false), R"(,"previous_bank":"board-control","previous_hex":")" +
                               bytes(0x56, 256) + '"', "");
    checkRefresh(valid(fullWindows), oracle(0xa7, 0, 256), "6A", 256, false, false);
    checkRefresh(valid(capture(false, 1, true)), "prior grid", "A7", 1, true, false);
}

void rejects() {
    const auto source = capture(false, 1, true), split = capture(true, 1, false);
    invalid(replace(source, "wrx90e", "trx50"));
    invalid(replace(replace(source, "wrx90e", "trx50"), "WRX90E", "TRX50"));
    invalid(replace(source, "4130", "32902"));
    invalid(replace(source, "WRX90E", "wrx90e"));
    invalid(replace(source, "linux\"", "other\""));
    invalid(replace(source, "linux\"", "windows\""));
    invalid(replace(split, "windows\"", "linux\""));
    invalid(replace(source, R"("bank":"tmc-storage")", R"("bank":3)"));
    invalid(replace(source, R"("bank":"tmc-storage")", R"("bank":"initial")"));
    invalid(replace(source, R"("pages":{)", R"("pages":{"unknown":"00",)"));
    invalid(replace(source, "\"A7\"", "\"AX\""));
    invalid(replace(source, "\"A7\"", "\"A\""));
    invalid(replace(source, "\"A7\"", '"' + std::string(514, '0') + '"'));
    invalid(replace(source, "true,", "\"true\","));
    invalid(replace(source, "prior grid", std::string(2874, 'x')));
    invalid(replace(source, "\"vertical\":17", "\"vertical\":-1"));
    invalid(replace(source, "\"horizontal\":81", "\"horizontal\":2147483648"));
    invalid(replace(source, R"("inputs":{)", R"("inputs":{"address":128,)"));
    invalid(replace(source, R"("prior":{)", R"("prior":{"write":true,)"));
    invalid(replace(split, R"("prefix":1)", R"("prefix":2)"));
    invalid(replace(split, R"("prefix":1)", R"("prefix":257)"));
    invalid(replace(split, R"("prefix":1)", R"("prefix":1.5)"));
    invalid(replace(split, R"("previous_bank":"board-control",)", ""));
    invalid(replace(split, "board-control", "raw"));
    invalid(replace(split, bytes(0x56, 256), bytes(0x56, 255)));
    const Edits rawBank{{"lineEdit_3", "FF"}}, missingPage{{"lineEdit_3", "0"}}, write{{"pushButton", "01"}};
    invalid(source, &rawBank);
    invalid(source, &missingPage);
    invalid(source, &write);
    expect(field(valid(source), "lineEdit_2").display == "A7", "Prior rejection contaminated the next view");
}
}

int main() {
    try {
        sweepBoundaries();
        fixtureEdits();
        rejects();
        std::cout << accepted << " accepted and " << rejected << " rejected WRX90E ECRAM public inputs\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
