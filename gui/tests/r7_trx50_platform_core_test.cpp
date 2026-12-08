// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <stdexcept>

namespace {
using namespace octool::core;
using Edits = std::map<std::string, std::string>;
unsigned loads = 0, edited = 0, rejected = 0, comparisons = 0;
std::set<std::string> fixtures;

void require(bool condition, const std::string &message) {
    if (!condition) throw std::runtime_error(message);
}

std::string fixture(const std::string &name) {
    const std::string source = __FILE__;
    const auto directory = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream file(directory + "../../analysis/fixtures/r7-" + name + ".json", std::ios::binary);
    require(file.good(), "Cannot open fixture " + name);
    fixtures.insert(name);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::string change(std::string text, const std::string &from, const std::string &to) {
    const auto at = text.find(from);
    require(at != std::string::npos, "Missing capture component " + from);
    text.replace(at, from.size(), to);
    return text;
}

const BoardPanelField &field(const BoardPanelResult &out, const std::string &name) {
    const auto found = std::find_if(out.fields.begin(), out.fields.end(),
        [&](const BoardPanelField &row) { return row.control == name; });
    require(found != out.fields.end(), out.action + " missing " + name);
    return *found;
}

BoardPanelResult open(const std::string &json) {
    auto out = decodeBoardPanelCapture(json);
    require(!out.error, "Import " + out.action + " failed: " + out.detail);
    ++loads;
    return out;
}

BoardPanelResult edit(const std::string &json, const Edits &values) {
    auto out = simulateBoardPanelEdit(json, values);
    require(!out.error, "Edit " + out.action + " failed: " + out.detail);
    ++edited;
    return out;
}

void reject(const BoardPanelResult &out) {
    require(out.error && !out.detail.empty() && out.fields.empty() && out.panelTextEdits.empty() &&
            !out.tmcState.available && out.firstEnableReadback == -1, "Unexpected state for rejected " + out.action);
    ++rejected;
}

void fixtureRoutes() {
    struct Case { const char *name, *board, *action, *widget, *display; std::size_t editors; };
    const Case cases[] = {
        {"trx50-a-rails-apply", "tr5", "fallback-rail-apply", "label_14", "1300", 2},
        {"trx50-a-rails-parents", "tr5", "fallback-rail-refresh", "label_47", "-11", 0},
        {"trx50-a-rails-pending", "tr5", "fallback-rail-refresh", "rail_status", "pending soc_offset", 0},
        {"trx50-b-fallback-first-apply", "tr5", "fallback-first-apply", "tmc_stored_word", "396", 13},
        {"trx50-b-fallback-first-parent", "tr5", "fallback-first-apply", "label_49", "-15", 13},
        {"trx50-c-linux-apply", "tr5", "fallback-vrm-feedback", "label_23", "255", 8},
        {"trx50-c-linux-partial", "tr5", "fallback-vrm-feedback", "label_23", "102", 8},
        {"trx50-c-windows-apply", "tr5", "fallback-vrm-feedback", "label_32", "4", 8},
        {"trx50-c-windows-refresh", "tr5", "fallback-vrm-refresh", "label_22", "221", 0},
        {"trx50-d-opening", "trx50", "mb2-named-publication", "label_27", "3", 0},
        {"trx50-d-offsets-pending", "trx50", "mb2-named-publication", "label_42", "TMC", 0},
        {"trx50-d-checkbox-pending", "trx50", "mb2-named-publication", "checkBox", "false", 0},
        {"wrx90-c-opening", "wrx90e", "mb2-named-refresh", "label_8", "1045", 16},
        {"wrx90-c-sparse", "wrx90e", "mb2-named-refresh", "label_27", "4", 16},
        {"wrx90-c-mc-pending", "wrx90e", "mb2-named-refresh", "label_14", "1117", 15}
    };
    for (const auto &test : cases) {
        const auto json = fixture(test.name);
        const auto out = open(json);
        const bool fallback = out.board == "tr5";
        require(out.board == test.board && out.action == test.action &&
                out.panel == (fallback ? "tr5_mb" : "tr5_mb2") && out.panelTextEdits.size() == test.editors &&
                field(out, test.widget).display == test.display, std::string("Fixture ") + test.name);
        reject(decodeBoardPanelCapture(change(json, "4130", "32902")));
        if (fallback)
            reject(decodeBoardPanelCapture(change(json, "Pro WS trx50-SAGE WIFI", "Pro WS TRX50-SAGE WIFI")));
        else
            reject(decodeBoardPanelCapture(change(json, out.dmiProduct, "Pro WS trx50-SAGE WIFI")));
        if (!test.editors) reject(simulateBoardPanelEdit(json, {{"lineEdit_2", "1000"}}));
    }

    const auto linuxCapture = fixture("trx50-a-rails-parents");
    const auto noBdf = change(linuxCapture, R"("tr5_bdf": 262)", R"("tr5_bdf": -1)");
    reject(decodeBoardPanelCapture(noBdf));
    require(open(change(noBdf, R"("shimada": false)", R"("shimada": true)")).panel == "tr5_mb", "Shimada");
    for (const auto &name : {"trx50-a-rails-apply", "trx50-b-fallback-first-apply"})
        reject(decodeBoardPanelCapture(change(fixture(name), R"("linux")", R"("windows")")));

    const auto windows = fixture("trx50-c-windows-apply");
    const auto otherVendor = change(windows, "4130", "4098");
    reject(decodeBoardPanelCapture(otherVendor));
    reject(decodeBoardPanelCapture(change(windows, "5284", "0")));
    require(open(change(otherVendor, R"("tr5_menu_flag": false)", R"("tr5_menu_flag": true)")).panel == "tr5_mb",
            "Windows menu flag with alternate AMD vendor");
    const auto named = fixture("trx50-d-opening");
    const auto both = change(named, "Pro WS TRX50-SAGE WIFI", "WRX90E TRX50");
    reject(decodeBoardPanelCapture(both));
    require(open(change(both, R"("trx50")", R"("wrx90e")")).board == "wrx90e", "Named DMI priority");
    reject(decodeBoardPanelCapture(change(named, R"("windows")", R"("linux")")));
}

void fallbackEdits() {
    const auto first = fixture("trx50-b-fallback-first-apply");
    const Edits values{{"lineEdit","1050"},{"lineEdit_2","1000"},{"lineEdit_3","1100"},{"lineEdit_4","1818"},
        {"lineEdit_5","1040"},{"lineEdit_7","1000"},{"lineEdit_12","1008"},{"lineEdit_17","2375"},
        {"lineEdit_20","-5"},{"lineEdit_21","-10"},{"lineEdit_22","+15"},{"lineEdit_23","-20"},{"checkBox","1"}};
    const auto out = edit(first, values);
    require(out.panelTextEdits.size() == values.size(), "First Apply form cardinality");
    const std::string form[] = {"lineEdit","lineEdit_2","lineEdit_3","lineEdit_4","lineEdit_5","lineEdit_7",
        "lineEdit_12","lineEdit_17","lineEdit_20","lineEdit_21","lineEdit_22","lineEdit_23","checkBox"};
    for (std::size_t i = 0; i < out.panelTextEdits.size(); ++i) {
        const auto &input = out.panelTextEdits[i];
        require(input.control == form[i] && input.value == values.at(form[i]), "Form ordering or saved edit " + form[i]);
        require(i == 12 ? input.minimumIndex == 0 && input.maximumIndex == 1 : input.maximumIndex < 0,
                "First Apply editor type " + form[i]);
    }
    // The first Apply visits MC and Vcore1 before PLL. The layout puts PLL fourth.
    const std::vector<std::string> buttons{"lineEdit","lineEdit_2","lineEdit_3","lineEdit_5","lineEdit_7","lineEdit_4",
        "lineEdit_12","lineEdit_17","lineEdit_20","lineEdit_21","lineEdit_22","lineEdit_23"};
    std::vector<std::string> requests;
    for (const auto &row : out.fields)
        if (row.control.compare(0, 8, "request_") == 0) requests.push_back(row.control.substr(8));
    require(requests == buttons, "First Apply request order");
    require(field(out,"request_lineEdit_20").raw == "blocked by lineEdit" &&
            field(out,"request_lineEdit_23").raw == "blocked by lineEdit_2" &&
            out.panelTextEdits[11].label == "-15" && field(out,"label_48").display == "TMC",
            "Late offset editors and original Core1 caption");
    require(field(out,"label_11").display == "1810" && field(out,"label_25").display == "1005" &&
            field(out,"label_35").display == "2400" && out.tmcState.storedWord == 380, "Refreshed fixed rails and TMC");
    require(field(out,"requested_checkBox").display == "true" && field(out,"checkBox").raw == "160" &&
            field(out,"checkBox").display == "false" && out.firstEnableReadback == 0, "Independent Enable read");
    require(&field(out,"request_lineEdit_23") < &field(out,"pushButton") &&
            &field(out,"pushButton") < &field(out,"d1_5") && !field(out,"d1_6").visible, "Apply/refresh order");
    const auto opposite = edit(change(first, R"("enable_byte": 160)", R"("enable_byte": 171)"), {{"checkBox","0"}});
    require(opposite.firstEnableReadback == 1 && field(opposite,"requested_checkBox").display == "false",
            "Independent Enable sample after clear");

    const auto rails = fixture("trx50-a-rails-apply");
    const auto railView = edit(rails, {{"lineEdit_2","1249"}});
    // Feed equivalent captured scalar returns into the full slot. Track A independently acquires the words.
    const auto readback = first.find(R"("readback")");
    require(readback != std::string::npos, "Missing post-modal sample");
    auto sample = change(first.substr(readback), R"("vsoc": 750)", R"("vsoc": 1246)");
    sample = change(sample, R"("mc": 1000)", R"("mc": 1300)");
    sample = change(sample, R"("soc": 15)", R"("soc": 7)");
    sample = change(sample, R"("misc": 25)", R"("misc": -3)");
    const auto fullView = edit(first.substr(0, readback) + sample, {{"lineEdit_2","1249"},{"lineEdit_7","1301"}});
    const Edits projected{{"label_9","1246"},{"label_10","1300"},{"label_14","1300"},{"label_42","0"},{"label_47","-3"}};
    for (const auto &row : projected)
        require(field(railView,row.first).display == row.second && field(fullView,row.first).display == row.second,
                "Rail and first Apply disagree at " + row.first);
    require(field(railView,"label_9").raw == "319" && field(fullView,"label_9").raw == "vrm1928 vrm1928::rd_vcore = 1246",
            "Word and returned helper value");
    const auto pending = open(fixture("trx50-a-rails-pending"));
    require(field(pending,"label_9").raw.empty() && field(pending,"label_9").display == "980" &&
            field(pending,"d1_5").display == "102", "Pending rail refresh and earlier clock publication");

    const auto second = fixture("trx50-c-windows-apply");
    const auto vrm = edit(second, {{"lineEdit_13","3"}});
    require(field(vrm,"request_lineEdit_15").display == "3" && field(vrm,"label_32").display == "4" &&
            field(vrm,"label_47").display == "35" && field(vrm,"label_49").display == "Core1 Offset", "PE second Apply");
    const auto partial = open(fixture("trx50-c-linux-partial"));
    require(field(partial,"label_32").display == "6" && field(partial,"label_23").display == "102" &&
            field(partial,"checkBox").display == "false" && partial.firstEnableReadback == -1, "Linux second Apply prefix");
    reject(simulateBoardPanelEdit(first, {{"lineEdit_13","3"}}));
    reject(simulateBoardPanelEdit(second, {{"lineEdit_23","-20"}}));
    reject(simulateBoardPanelEdit(rails, {{"checkBox","1"}}));
    const auto reopened = open(first);
    require(reopened.tmcState.storedWord == 396 && reopened.firstEnableReadback == 0 &&
            reopened.panelTextEdits[11].value.empty(), "Reopened capture kept transient edits");
}

const std::array<const char *,14> labels{{"label_8","label_9","label_10","label_11","label_12","label_14","label_25",
    "label_35","label_40","label_42","label_47","label_48","label_20","label_27"}};

// Fixed TRX50 D original "open", "empty", "three-edits" callbacks with D2 and 6c absent.
std::string namedHistory(bool reentry, const std::string &stop) {
    const std::string first = R"({"edits":{},"selectors":[[160,7,0],[153,8,1],[167,9,0],[181,10,1],[285,0,1]],)"
        R"("smb":[133,3],"loadline":[2,3,4,5],"clocks":[100.5,100,101],"enable":40})";
    const std::string later = R"("selectors":[[170,11,1],[155,12,0],[180,13,1],[164,14,0],[293,0,0]],)"
        R"("smb":[6,131],"loadline":[6,7,8,1],"clocks":[101.5,102,103],"enable":)";
    auto steps = first;
    if (reentry) {
        steps += R"(,{"edits":{},)" + later + "96}";
        steps += R"(,{"edits":{"lineEdit_5":"1100","lineEdit_21":"12","lineEdit_8":"6"},)" + later + "104}";
    }
    if (!stop.empty()) steps.insert(steps.size() - 1, ",\"stop_before\":\"" + stop + "\"");
    return R"({"schema":1,"board":"trx50","pci_vendor":4130,"dmi_product":"Pro WS TRX50-SAGE WIFI",)"
        R"("action":"mb2-named-refresh","inputs":{"original_os":"windows","responds_at_d2":false,)"
        R"("responds_at_6c":false,"refreshes":[)" + steps + "]}}";
}

std::string asWrx(std::string capture) {
    capture = change(capture, R"("trx50")", R"("wrx90e")");
    return change(capture, "Pro WS TRX50-SAGE WIFI", "Pro WS WRX90E-SAGE SE");
}

void namedPublication() {
    const std::array<const char *,14> opening{{"1045","1010","1150","1830","1080","1113","975",
        "2400","35","40","50","45","2","3"}};
    const std::array<const char *,14> initial{{"Vcore0","VSOC","VDDIO","1.8VPLL","Vcore1","MC Volt","C1V0",
        "TMC","TMC","TMC","TMC","TMC","VCore0 LL","VCore1 LL"}};
    auto changed = opening;
    changed[4] = "1145";
    changed[9] = "60";
    changed[12] = "6";
    const auto openingFile = fixture("trx50-d-opening"), laterFile = fixture("trx50-d-checkbox-pending");
    for (bool reentry : {false,true}) {
        const auto &current = reentry ? changed : opening;
        const auto &previous = reentry ? opening : initial;
        for (std::size_t count = 0; count <= 16; ++count) {
            std::string stop;
            if (count < 14) stop = std::string("label/") + labels[count];
            else if (count == 14) stop = "checkbox/read";
            else if (count == 15) stop = "checkbox/set";
            const auto acquisition = namedHistory(reentry, stop);
            const std::string prefix = R"("completed_events": )";
            const auto snapshot = change(reentry ? laterFile : openingFile, prefix + (reentry ? "15" : "16"),
                                         prefix + std::to_string(count));
            for (bool wrx : {false,true}) {
                const auto history = open(wrx ? asWrx(acquisition) : acquisition);
                const auto cached = open(wrx ? asWrx(snapshot) : snapshot);
                for (const auto *out : {&history,&cached}) {
                    require(out->board == (wrx ? "wrx90e" : "trx50") && out->panel == "tr5_mb2", "Named board route");
                    const auto start = out == &history ? 2u : 0u;
                    require(out->fields.size() >= start + 15, "Incomplete named TR5 view");
                    for (std::size_t i = 0; i < labels.size(); ++i) {
                        const auto &row = out->fields[start + i];
                        require(row.control == labels[i] && row.raw == current[i] && row.visible &&
                                row.display == (i < count ? current[i] : previous[i]), "Named label " + std::string(labels[i]));
                    }
                    const auto &box = out->fields[start + 14];
                    require(box.control == "checkBox" && box.label == "Enable" &&
                            box.raw == (count < 15 ? "No current read return" : reentry ? "104" : "40") &&
                            box.display == (count == 16 ? "true" : reentry ? "false" : "Unobserved"), "Named Enable boundary");
                    require(out->firstEnableReadback == (count == 16 ? 1 : -1) &&
                            field(*out,"first_refresh").display == (!reentry && count < 16 ? "true" : "false"),
                            "Named first-refresh gate");
                }
                require(history.panelTextEdits.size() == 15 && cached.panelTextEdits.empty(), "Named edit contract");
                ++comparisons;
            }
        }
    }
    auto sparse = fixture("wrx90-c-sparse");
    sparse = change(change(sparse, R"("wrx90e")", R"("trx50")"), "Pro WS WRX90E-SAGE SE", "Pro WS TRX50-SAGE WIFI");
    const auto revised = edit(sparse, {{"lineEdit_13","1"}});
    require(revised.panelTextEdits.size() == 16 && revised.panelTextEdits.back().control == "lineEdit_13" &&
            revised.panelTextEdits.back().value == "1" && field(revised,"label_27").display == "6" &&
            field(open(sparse),"label_27").display == "4", "Last named editor and reopened sample");
}
}

int main() {
    try {
        fixtureRoutes();
        fallbackEdits();
        namedPublication();
        std::cout << fixtures.size() << " shipped fixtures, " << loads << " public imports, " << edited
                  << " public edits, " << rejected << " rejections, " << comparisons << " named publication pairs\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
