// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace octool::core;
unsigned accepted = 0, rejected = 0, assertions = 0;

void expect(bool ok, const std::string &why) {
    ++assertions;
    if (!ok) throw std::runtime_error(why);
}

std::string fixture(const char *name) {
    const std::string source = __FILE__;
    const auto directory = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream input(directory + "../../analysis/fixtures/r7-trx50-d-" + name + ".json",
                        std::ios::binary);
    if (!input) throw std::runtime_error(std::string("Missing fixture ") + name);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::string replace(std::string text, const std::string &from, const std::string &to) {
    const auto at = text.find(from);
    if (at == std::string::npos) throw std::runtime_error("Test input lacks " + from);
    text.replace(at, from.size(), to);
    return text;
}

BoardPanelResult decode(const std::string &json) {
    const auto out = decodeBoardPanelCapture(json);
    expect(!out.error && out.panel == "tr5_mb2" && out.panelTextEdits.empty(), out.detail);
    ++accepted;
    return out;
}

void reject(const BoardPanelResult &out) {
    expect(out.error != 0 && !out.detail.empty() && out.fields.empty() &&
           out.panelTextEdits.empty() && out.firstEnableReadback == -1,
           "Invalid capture leaked output or succeeded: " + out.detail);
    ++rejected;
}

// Windows original display-a opening, then the re-entry with three nonempty edits.
// The initial translations and ordered return values are in r7-trx50-d-rea.json.
struct Row {
    const char *id, *caption, *initial, *opening, *threeEdits;
};
const std::array<Row, 14> rows{{
    {"label_8", "Vcore0", "Vcore0", "1045", "1045"},
    {"label_9", "VSOC", "VSOC", "1010", "1010"},
    {"label_10", "VDDIO", "VDDIO", "1150", "1150"},
    {"label_11", "1.8VPLL", "1.8VPLL", "1830", "1830"},
    {"label_12", "Vcore1", "Vcore1", "1080", "1145"},
    {"label_14", "MC Volt", "MC Volt", "1113", "1113"},
    {"label_25", "C1V0", "C1V0", "975", "975"},
    {"label_35", "TMC", "TMC", "2400", "2400"},
    {"label_40", "Core0 Offset", "TMC", "35", "35"},
    {"label_42", "Soc Offset", "TMC", "40", "60"},
    {"label_47", "Misc Offset", "TMC", "50", "50"},
    {"label_48", "Core1 Offset", "TMC", "45", "45"},
    {"label_20", "VCore0 LL", "VCore0 LL", "2", "6"},
    {"label_27", "VCore1 LL", "VCore1 LL", "3", "3"}
}};

void verifyPrefix(const BoardPanelResult &out, unsigned events, bool opening) {
    const auto published = std::min<unsigned>(events, 14);
    expect(out.fields.size() == 19, "Missing readout or status field");
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto &row = rows[i];
        const auto &field = out.fields[i];
        const auto value = opening ? row.opening : row.threeEdits;
        const auto previous = opening ? row.initial : row.opening;
        expect(field.control == row.id && field.label == row.caption && field.visible &&
               field.raw == value && field.display == (i < published ? value : previous),
               std::string("Publication prefix at ") + row.id);
    }
    const auto &box = out.fields[14];
    expect(box.control == "checkBox" && box.label == "Enable" && box.visible &&
           box.raw == (events < 15 ? "No current read return" : opening ? "40" : "104") &&
           box.display == (events == 16 ? "true" : opening ? "Unobserved" : "false"),
           "Enable read and setter boundaries");
    expect(out.firstEnableReadback == (events == 16 ? 1 : -1), "Fresh Enable publication");
    expect(out.fields[15].control == "published_labels" &&
           out.fields[15].display == std::to_string(published), "Completed label setters");
    expect(out.fields[16].control == "enable_read_returned" &&
           out.fields[16].display == (events >= 15 ? "true" : "false"), "Enable read returned");
    expect(out.fields[17].control == "checkbox_setter_returned" &&
           out.fields[17].display == (events == 16 ? "true" : "false"), "Enable setter returned");
    expect(out.fields[18].control == "first_refresh" && out.fields[18].raw == (opening ? "true" : "false") &&
           out.fields[18].display == (opening && events < 16 ? "true" : "false"), "First-refresh gate");
}

void publication(const std::string &opening, const std::string &pending) {
    for (unsigned count = 0; count <= 16; ++count) {
        const std::string boundary = "\"completed_events\": " + std::to_string(count);
        verifyPrefix(decode(replace(opening, "\"completed_events\": 16", boundary)), count, true);
        verifyPrefix(decode(replace(pending, "\"completed_events\": 15", boundary)), count, false);
    }
    verifyPrefix(decode(fixture("offsets-pending")), 7, true);
    const auto previousTrue = replace(pending, "\"enable\": 96", "\"enable\": 40");
    const auto clearing = replace(previousTrue, "\"enable\": 104", "\"enable\": 96");
    const auto waiting = decode(clearing);
    expect(waiting.fields[14].raw == "96" && waiting.fields[14].display == "true" &&
           waiting.firstEnableReadback == -1, "Last checkbox stays checked during a clear-bit read");
    const auto cleared = decode(replace(clearing, "\"completed_events\": 15", "\"completed_events\": 16"));
    expect(cleared.fields[14].raw == "96" && cleared.fields[14].display == "false" &&
           cleared.firstEnableReadback == 0, "Unrelated EC bits left Enable checked");
    const auto extremes = decode(replace(replace(opening, "1045", "-2147483648"), "1150", "2147483647"));
    expect(extremes.fields[0].display == "-2147483648" && extremes.fields[2].display == "2147483647",
           "Signed decimal readout limits");
    const auto exact = decode(replace(replace(opening, "1045", "-1.05e2"), "1150", "-0"));
    expect(exact.fields[0].raw == "-105" && exact.fields[2].raw == "0", "Exact signed integer conversion");
}

void routing(const std::string &opening) {
    const auto trx = decode(opening);
    expect(trx.board == "trx50" && trx.dmiProduct == "Pro WS TRX50-SAGE WIFI" && trx.pciVendor == 0x1022,
           "Wrong TRX50 identity");
    const auto amd1002 = decode(replace(opening, "4130", "4098"));
    expect(amd1002.board == "trx50" && amd1002.pciVendor == 0x1002, "AMD 1002 named TRX50 route");
    const auto wrx = replace(replace(opening, "\"trx50\"", "\"wrx90e\""), "TRX50-SAGE WIFI", "WRX90E-SAGE SE");
    verifyPrefix(decode(wrx), 16, true);
    const auto mixed = replace(replace(wrx, "Pro WS WRX90E-SAGE SE", "WRX90E/TRX50"), "4130", "4098");
    const auto other = decode(mixed);
    expect(other.board == "wrx90e" && other.dmiProduct == "WRX90E/TRX50" && other.pciVendor == 0x1002,
           "Mixed AMD named DMI lost its identity or ordering");
    verifyPrefix(other, 16, true);
    reject(decodeBoardPanelCapture(replace(mixed, "\"wrx90e\"", "\"trx50\"")));
    reject(decodeBoardPanelCapture(replace(opening, "TRX50-SAGE WIFI", "trx50-SAGE WIFI")));
    reject(decodeBoardPanelCapture(replace(opening, "TRX50-SAGE WIFI", "WRX90E-SAGE SE")));
    reject(decodeBoardPanelCapture(replace(opening, "4130", "32902")));
    reject(decodeBoardPanelCapture(replace(opening, "\"trx50\"", "\"tr5\"")));
    reject(decodeBoardPanelCapture(replace(replace(opening, "\"trx50\"", "\"tr5\""),
                                          "TRX50-SAGE WIFI", "trx50-SAGE WIFI")));
    reject(decodeBoardPanelCapture(replace(opening, "mb2-named-publication", "unknown-action")));
    reject(simulateBoardPanelEdit(opening, {{"lineEdit_13", "3"}}));
}

void invalidCaptures(const std::string &opening, const std::string &pending) {
    const std::array<std::array<const char *, 2>, 15> invalid{{
        {{"windows", "linux"}}, {{"\"original_os\"", "\"unknown_os\""}},
        {{"\"readings\": {", "\"extra\": true, \"readings\": {"}},
        {{"\"label_8\"", "\"unknown_label\""}}, {{"\"label_8\"", "\"label_9\""}},
        {{"1045", "\"1045\""}}, {{"1045", "10.500000001"}}, {{"1045", "-2147483649"}},
        {{"1045", "2147483648"}}, {{"\"completed_events\": 16", "\"completed_events\": -1"}},
        {{"\"completed_events\": 16", "\"completed_events\": 17"}},
        {{"\"completed_events\": 16", "\"completed_events\": 15.5"}},
        {{"\"enable\": 40", "\"absent\": 40"}}, {{"\"enable\": 40", "\"enable\": 256"}},
        {{"\"enable\": 40", "\"enable\": null"}}
    }};
    for (const auto &change : invalid)
        reject(decodeBoardPanelCapture(replace(opening, change[0], change[1])));
    reject(decodeBoardPanelCapture(replace(pending, "\"enable\": 96", "\"extra\": 0, \"enable\": 96")));
    reject(decodeBoardPanelCapture(replace(pending, "\"enable\": 96", "\"enable\": -1")));
    reject(decodeBoardPanelCapture(replace(pending, "\"label_42\"", "\"previous_bad_label\"")));
    const auto missing = fixture("offsets-pending");
    reject(decodeBoardPanelCapture(replace(missing, "\"completed_events\": 7", "\"completed_events\": 15")));
    reject(decodeBoardPanelCapture(replace(missing, "\"completed_events\": 7", "\"completed_events\": 16")));
}
}

int main() {
    try {
        const auto opening = fixture("opening");
        const auto pending = fixture("checkbox-pending");
        publication(opening, pending);
        routing(opening);
        invalidCaptures(opening, pending);
        std::cout << "accepted=" << accepted << " rejected=" << rejected << " assertions=" << assertions << '\n';
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
