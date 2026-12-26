// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "r7_wrx90_c.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <stdexcept>

using namespace octool::core;
namespace {
using Edits = std::map<std::string, std::string>;
unsigned accepted = 0, rejected = 0, publications = 0;

void expect(bool value, const std::string &message) {
    if (!value) throw std::runtime_error(message);
}

std::string fixture(const std::string &name) {
    const std::string source = __FILE__;
    const auto base = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream in(base + "../../analysis/fixtures/r7-wrx90-c-" + name + ".json", std::ios::binary);
    expect(in.good(), "Missing named TR5 fixture " + name);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string replace(std::string text, const std::string &from, const std::string &to) {
    const auto at = text.find(from);
    expect(at != std::string::npos, "Test input lacks " + from);
    text.replace(at, from.size(), to);
    return text;
}

const BoardPanelField &field(const BoardPanelResult &out, const char *id) {
    for (const auto &f : out.fields) if (f.control == id) return f;
    throw std::runtime_error(std::string("Missing control ") + id);
}

BoardPanelResult valid(const std::string &input, const Edits *edits = nullptr) {
    const auto result = edits ? simulateBoardPanelEdit(input, *edits) : decodeBoardPanelCapture(input);
    expect(result.error == 0 && result.panel == "tr5_mb2", result.detail);
    ++accepted;
    return result;
}

void invalid(const std::string &input, const Edits *edits = nullptr) {
    const auto result = edits ? simulateBoardPanelEdit(input, *edits) : decodeBoardPanelCapture(input);
    expect(result.error != 0 && result.fields.empty() && result.panelTextEdits.empty(), "Incomplete rejection " + result.detail);
    ++rejected;
}

const std::array<const char *, 14> labels{{"label_8", "label_9", "label_10", "label_11",
    "label_12", "label_14", "label_25", "label_35", "label_40", "label_42", "label_47", "label_48",
    "label_20", "label_27"}};
const Tr5Mb2Readings opening{{1045, 1015, 1125, 1780, 1090, 1085, 1015, 2400, 15, 10, 25, 20, 2, 4}};
const std::string queried = "lineEdit lineEdit_20 lineEdit_2 lineEdit_21 lineEdit_5 lineEdit_23 "
                            "lineEdit_3 lineEdit_22 lineEdit_7 lineEdit_12 lineEdit_4 lineEdit_8 lineEdit_13";

void numeric(const BoardPanelResult &out, const Tr5Mb2Readings &expected) {
    std::size_t pos = 0;
    for (const auto &f : out.fields) if (f.control.compare(0, 6, "label_") == 0) {
        expect(pos < expected.size() && f.control == labels[pos], "Readout setter order");
        const auto value = std::to_string(expected[pos++]);
        expect(f.raw == value && f.display == value, "Unexpected cached or published " + f.control);
    }
    expect(pos == labels.size(), "Incomplete readout publication");
}

std::string holdOpening(const std::string &name) {
    return replace(fixture("opening"), "\"edits\": {}", "\"stop_before\":\"" + name + "\", \"edits\": {}");
}

void refreshHistory() {
    const auto start = valid(fixture("opening"));
    numeric(start, opening);
    expect(field(start, "queried_edits").display == queried && field(start, "sampled_edits").display == queried &&
           field(start, "first_refresh").raw == "true" && field(start, "first_refresh").display == "false",
           "First refresh gates");
    expect(field(start, "checkBox").display == "false" && field(start, "checkBox").raw == "16" &&
           field(start, "d1_5").display == "100.5" && field(start, "d1_6").display == "100" &&
           field(start, "d1_6").visible && start.panelTextEdits.size() == 16, "External clocks or editors");
    auto mix = opening;
    mix[1] = 0;
    mix[8] = 30;
    mix[12] = 4;
    const auto input = fixture("sparse");
    const auto selected = valid(input);
    numeric(selected, mix);
    expect(field(selected, "sampled_edits").display == "lineEdit_20 lineEdit_2 lineEdit_8" &&
           field(selected, "checkBox").display == "true" && field(selected, "first_refresh").raw == "false" &&
           field(selected, "d1_5").raw == "Previous edit" && field(selected, "completed_refreshes").display == "3",
           "Sparse history");
    const Edits empty{{"lineEdit_20", ""}, {"lineEdit_2", ""}, {"lineEdit_8", ""}, {"lineEdit_17", "2800"}};
    const auto retained = valid(input, &empty);
    numeric(retained, opening);
    expect(field(retained, "queried_edits").display == queried && field(retained, "sampled_edits").display.empty() &&
           field(retained, "callback_order").display ==
           "mode/0/40/0 controller/new/0 controller/new/1 shared/enter checkbox/read checkbox/set controller/drop/1 controller/drop/0",
           "Empty later edits still run the native mode, constructors, publication and destructors");
    const Edits texts{{"lineEdit", " "}, {"lineEdit_21", "0"}, {"lineEdit_13", u8"\u754c"}, {"d1_5", "retained CLK1"}};
    mix[0] = 1110;
    mix[9] = 40;
    mix[13] = 6;
    const auto edited = valid(input, &texts);
    numeric(edited, mix);
    expect(field(edited, "d1_5").display == "retained CLK1" &&
           field(edited, "sampled_edits").display == "lineEdit lineEdit_20 lineEdit_2 lineEdit_21 lineEdit_8 lineEdit_13",
           "Non-numeric, zero and whitespace all open independent sampling gates");
    const auto other = valid(replace(replace(fixture("opening"), "\"wrx90e\"", "\"trx50\""),
                                     "WRX90E-SAGE SE", "TRX50-SAGE WIFI"));
    numeric(other, opening);
    const auto alternate = valid(replace(fixture("opening"), "\"responds_at_6c\": false", "\"responds_at_6c\": true"));
    auto alt = opening;
    alt[12] = 3;
    alt[13] = 5;
    numeric(alternate, alt);
}

void acquisitionCuts() {
    const auto input = fixture("mc-pending");
    const auto mode = valid(input);
    expect(field(mode, "label_14").raw == "1132" && field(mode, "label_14").display == "1117" &&
           field(mode, "sampled_edits").display == "lineEdit_7" && field(mode, "checkBox").display == "true" &&
           field(mode, "published_labels").display == "0" && field(mode, "completed_refreshes").display == "2",
           "Pending MC mode exposes candidate and retains previous widget");
    expect(field(mode, "d1_5").display == "101" && !field(mode, "d1_6").visible && mode.panelTextEdits.size() == 15,
           "Internal clock branch");
    const auto low = valid(replace(input, "lineEdit_7/ec/5", "lineEdit_7/ec/8"));
    expect(field(low, "label_14").raw == "256" && field(low, "label_14").display == "1117",
           "Pending low byte after a new high byte");
    const auto finished = valid(replace(input, ",\n        \"stop_before\": \"lineEdit_7/ec/5\"", ""));
    expect(field(finished, "label_14").raw == "1100" && field(finished, "label_14").display == "1100",
           "MC mode fallback after the same getter returns");
    const auto firstLow = valid(holdOpening("lineEdit_20/ec/10"));
    expect(field(firstLow, "label_8").raw == "1045" && field(firstLow, "label_8").display == "Vcore0" &&
           field(firstLow, "label_40").raw == "0" && field(firstLow, "label_40").display == "TMC" &&
           field(firstLow, "first_refresh").display == "true" && field(firstLow, "checkBox").display == "Unobserved",
           "Constructor placeholders before shared publication");
    const auto halfwayClock = valid(holdOpening("clock/external0"));
    expect(field(halfwayClock, "d1_5").display == "100.5" && field(halfwayClock, "d1_6").display.empty() &&
           field(halfwayClock, "queried_edits").display.empty(), "Ordered clock setters");
    const auto preEnable = valid(holdOpening("checkbox/read"));
    numeric(preEnable, opening);
    expect(field(preEnable, "enable_read_returned").display == "false" && field(preEnable, "checkBox").display == "Unobserved" &&
           field(preEnable, "first_refresh").display == "true", "Checkbox read is after all numeric labels");
    const auto heldSetter = valid(holdOpening("checkbox/set"));
    expect(field(heldSetter, "checkBox").raw == "16" && field(heldSetter, "checkBox").display == "Unobserved" &&
           field(heldSetter, "first_refresh").display == "true", "Gate still set in checkbox callback");
    const auto cleared = valid(holdOpening("controller/drop/1"));
    expect(field(cleared, "checkBox").display == "false" && field(cleared, "first_refresh").display == "false" &&
           field(cleared, "completed_refreshes").display == "0", "Gate cleared before the first destructor");
    for (std::size_t n = 0; n < labels.size(); ++n) {
        const auto partial = valid(holdOpening(std::string("label/") + labels[n]));
        expect(field(partial, "published_labels").display == std::to_string(n), "Wrong partial label count");
        for (std::size_t i = 0; i < labels.size(); ++i)
            expect(field(partial, labels[i]).display == (i < n ? std::to_string(opening[i]) :
                   tr5Mb2InitialView().labels[i]), "Wrong first-publication prefix");
    }
}

void publisher() {
    auto signedValues = opening;
    signedValues[0] = std::numeric_limits<std::int32_t>::min();
    signedValues[13] = std::numeric_limits<std::int32_t>::max();
    for (std::size_t count = 0; count <= 16; ++count) {
        auto view = tr5Mb2InitialView();
        publishTr5Mb2Readings(opening, 8, 16, view);
        BoardPanelResult result;
        publishTr5Mb2Readings(signedValues, 16, count, view, &result);
        ++publications;
        expect(field(result, "label_8").display == (count ? "-2147483648" : "1045") &&
               field(result, "label_27").display == (count >= 14 ? "2147483647" : "4") &&
               field(result, "enable_read_returned").display == (count >= 15 ? "true" : "false") &&
               field(result, "checkBox").display == (count == 16 ? "false" : "true"), "Shared publisher prefix");
    }
    auto view = tr5Mb2InitialView();
    bool rangeError = false;
    try { publishTr5Mb2Readings(opening, 0, 17, view); }
    catch (const std::invalid_argument &) { rangeError = true; }
    expect(rangeError, "Unknown shared publication stage");
}

void rejects() {
    const auto first = fixture("opening");
    invalid(replace(first, "windows", "linux"));
    invalid(replace(first, "4130", "32902"));
    invalid(replace(first, "WRX90E", "wrx90e"));
    invalid(replace(first, "\"responds_at_6c\": false", "\"responds_at_6c\": 0"));
    invalid(replace(first, "[160,3,0]", "[65536,3,0]"));
    invalid(replace(first, "[160,3,0]", "[160,3,256]"));
    invalid(replace(first, "[3,130]", "[3]"));
    invalid(replace(first, "[2,4,3,5]", "[2,0,3,5]"));
    invalid(replace(first, "[2,4,3,5]", "[2,9,3,5]"));
    invalid(replace(first, "[100.5,100,101]", "[1e9999,100,101]"));
    invalid(replace(first, "\"enable\": 16", "\"enable\": 16.5"));
    invalid(replace(first, "\"edits\": {}", "\"edits\": {\"unknown\":\"0\"}"));
    invalid(replace(first, "\"edits\": {}", "\"edits\": {\"lineEdit\":0}"));
    invalid(replace(first, "\"edits\": {}", "\"unknown\": 4, \"edits\": {}"));
    invalid(holdOpening("lineEdit_17/ec/7"));
    invalid(holdOpening("clock/internal1"));
    invalid(replace(fixture("sparse"), "\"edits\": {}", "\"stop_before\": \"shared/enter\", \"edits\": {}"));
    invalid(replace(fixture("mc-pending"), "lineEdit_7/ec/5", "lineEdit/ec/5"));
    const Edits missing{{"bogus", "12"}}, hidden{{"d1_6", "100"}}, huge{{"lineEdit", std::string(65537, '1')}};
    invalid(first, &missing);
    invalid(fixture("mc-pending"), &hidden);
    invalid(first, &huge);
    const auto a = first.find("\"refreshes\": [") + std::string("\"refreshes\": [").size();
    const auto b = first.rfind(']');
    const auto step = first.substr(a, b - a);
    std::string many;
    for (unsigned i = 0; i < 32; ++i) many += (i ? "," : "") + step;
    expect(field(valid(first.substr(0, a) + many + first.substr(b)), "completed_refreshes").display == "32",
           "32-call bounded history");
    invalid(first.substr(0, a) + many + "," + step + first.substr(b));
    invalid(first.substr(0, a) + first.substr(b));
}
}

int main() {
    try {
        refreshHistory();
        acquisitionCuts();
        publisher();
        rejects();
        std::cout << "Accepted " << accepted << " public captures, rejected " << rejected
                  << ", verified " << publications << " shared label/checkbox prefixes.\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
