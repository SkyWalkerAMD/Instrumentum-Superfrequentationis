// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

using namespace octool::core;

namespace {
using Edits = std::map<std::string, std::string>;
unsigned accepted = 0, rejected = 0, checks = 0;

void expect(bool value, const std::string &message) {
    ++checks;
    if (!value) throw std::runtime_error(message);
}

std::string fixture(const std::string &name) {
    const std::string source = __FILE__;
    const auto dir = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream input(dir + "../../analysis/fixtures/" + name + ".json", std::ios::binary);
    expect(input.good(), "Missing capture " + name);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::string wrx(const std::string &name) { return fixture("r7-wrx90-" + name); }

std::string replaceOnce(std::string input, const std::string &from, const std::string &to) {
    const auto at = input.find(from);
    expect(at != std::string::npos, "Missing test input token " + from);
    input.replace(at, from.size(), to);
    return input;
}

BoardPanelResult open(const std::string &input) {
    auto result = decodeBoardPanelCapture(input);
    expect(result.error == 0, result.detail);
    ++accepted;
    return result;
}

BoardPanelResult edit(const std::string &input, const Edits &edits) {
    auto result = simulateBoardPanelEdit(input, edits);
    expect(result.error == 0, result.detail);
    ++accepted;
    return result;
}

void reject(const std::string &input, const Edits *edits = nullptr) {
    const auto result = edits ? simulateBoardPanelEdit(input, *edits) : decodeBoardPanelCapture(input);
    expect(result.error != 0 && !result.detail.empty() && result.fields.empty() &&
           result.panelTextEdits.empty() && result.firstEnableReadback == -1,
           "A rejected capture retained public data for " + result.action);
    ++rejected;
}

const BoardPanelField &field(const BoardPanelResult &result, const std::string &id) {
    const auto it = std::find_if(result.fields.begin(), result.fields.end(),
                                 [&](const BoardPanelField &f) { return f.control == id; });
    expect(it != result.fields.end(), result.action + " lacks " + id);
    return *it;
}

void value(const BoardPanelResult &result, const std::string &id, const char *raw, const char *display) {
    const auto &f = field(result, id);
    expect(f.raw == raw && f.display == display, result.action + " " + id + " = " + f.raw + " / " + f.display);
}

// The first six samples exercise every action. The remaining samples cover the other
// supported editions, fresh windows, retained widgets and the alternate startup route.
struct Capture {
    const char *file, *action, *panel, *id, *display;
    std::size_t editors;
};

const Capture captures[] = {
    {"d-windows-reopen", "ecram-viewer-lifecycle", "rw_ecram", "reader_state", "returned-without-sweep", 3},
    {"b-windows-split", "ecram-bank-view", "rw_ecram", "producer_prefix", "110", 2},
    {"c-opening", "mb2-named-refresh", "tr5_mb2", "label_8", "1045", 16},
    {"a-apply-1405", "tmc-slot5-apply-1405", "tr5_mb2", "tmc_readback", "0x0158", 1},
    {"a-startup-1405", "tmc-startup-1405", "tr5_mb2", "tmc_startup_stop", "0x9A42", 0},
    {"a-service-1405", "tmc-slot5-service-1405", "tr5_mb2", "tmc_pending_mask", "0x10", 0},
    {"d-linux-opening", "ecram-viewer-lifecycle", "rw_ecram", "windowTitle", "RW IOPort", 3},
    {"d-windows-overlap", "ecram-viewer-lifecycle", "rw_ecram", "last_timeout_ms", "6750", 3},
    {"b-linux-full", "ecram-bank-view", "rw_ecram", "lineEdit_2", "11", 2},
    {"b-linux-pending", "ecram-bank-view", "rw_ecram", "scan_bytes", "110", 2},
    {"c-sparse", "mb2-named-refresh", "tr5_mb2", "label_27", "4", 16},
    {"c-mc-pending", "mb2-named-refresh", "tr5_mb2", "published_labels", "0", 15},
    {"a-fallback-1405", "tmc-startup-1405", "tr5_mb2", "tmc_startup_stop", "0x03ED", 0}
};

void routes() {
    const std::string wrxDmi = "Pro WS WRX90E-SAGE SE", trxDmi = "Pro WS TRX50-SAGE WIFI";
    for (const auto &c : captures) {
        const auto result = open(wrx(c.file));
        expect(result.board == "wrx90e" && result.dmiProduct == wrxDmi && result.pciVendor == 0x1022 &&
               result.panel == c.panel && result.action == c.action && result.panelTextEdits.size() == c.editors &&
               field(result, c.id).display == c.display, std::string("Fixture route ") + c.file);
    }
    for (std::size_t i = 0; i < 6; ++i) {
        const auto &c = captures[i];
        const std::string action = c.action;
        const auto input = wrx(c.file);
        const auto amd = open(replaceOnce(input, "4130", "4098"));
        expect(amd.pciVendor == 0x1002 && field(amd, c.id).display == c.display, "Second AMD selector " + action);
        reject(replaceOnce(input, "4130", "32902"));
        reject(replaceOnce(input, wrxDmi, trxDmi));
        reject(replaceOnce(input, "\"wrx90e\"", "\"trx50\""));
        const auto trx = replaceOnce(replaceOnce(input, "\"wrx90e\"", "\"trx50\""), wrxDmi, trxDmi);
        if (action == "mb2-named-refresh") {
            const auto shared = open(trx);
            expect(shared.board == "trx50" && shared.dmiProduct == trxDmi && field(shared, c.id).display == c.display,
                   "Shared named TRX50 refresh");
        } else reject(trx);
        for (std::size_t other = 0; other < 6; ++other)
            if (i != other) reject(replaceOnce(input, action, captures[other].action));
        reject(replaceOnce(input, action, "unknown-panel-action"));
    }
    const Edits timerEdit{{"lineEdit_17", "2400"}}, offsetEdit{{"lineEdit", "10"}}, loadlineEdit{{"lineEdit_13", "1"}};
    reject(wrx("a-startup-1405"), &timerEdit);
    reject(wrx("a-service-1405"), &timerEdit);
    reject(wrx("b-linux-full"), &offsetEdit);
    reject(wrx("d-windows-reopen"), &loadlineEdit);
    reject(wrx("a-apply-1405"), &loadlineEdit);
    reject(replaceOnce(wrx("c-opening"), "\"windows\"", "\"linux\""));
    reject(replaceOnce(wrx("a-apply-1405"), "MBEC-X690-0139", "unknown-image"));
}

std::string hexByte(unsigned value) {
    const std::string digits = "0123456789ABCDEF";
    return {digits[(value >> 4) & 15u], digits[value & 15u]};
}

// Compare the complete native fixed-width view. Prefix and suffix are captured
// linear byte fixtures; the producer's bank can differ from the displayed selector.
void grid(const std::string &text, unsigned prefix, unsigned head, unsigned tail) {
    std::string header(8, ' ');
    for (unsigned c = 0; c < 16; ++c) header += std::string(8, ' ') + hexByte(c);
    header += '\n';
    expect(text.size() == 2873 && text.compare(0, header.size(), header) == 0, "EC grid header and size");
    for (unsigned r = 0; r < 16; ++r) {
        std::string row = hexByte(r * 16) + std::string(6, ' ');
        for (unsigned c = 0; c < 16; ++c) {
            const auto index = r * 16 + c;
            row += "      0x" + hexByte((index < prefix ? head : tail) + index);
        }
        row += '\n';
        expect(text.compare((r + 1) * header.size(), row.size(), row) == 0, "EC grid row " + std::to_string(r));
    }
}

void switchCaptures() {
    const auto viewFile = wrx("d-windows-reopen"), bankFile = wrx("b-windows-split");
    const auto namedFile = wrx("c-sparse"), applyFile = wrx("a-apply-1405");
    const auto viewer = edit(viewFile, {{"lineEdit_3", "02"}, {"lineEdit", "10"}, {"lineEdit_2", "9A"}});
    expect(field(viewer, "timer_callbacks").display == "1" && field(viewer, "textBrowser").display.empty() &&
           field(viewer, "reader_state").display == "returned-without-sweep", "Reopened viewer");
    value(viewer, "reader_run", "0", "false");
    const Edits viewerBank{{"lineEdit_3", field(viewer, "lineEdit_3").display},
                           {"lineEdit_2", field(viewer, "lineEdit_2").display}};
    const auto bank = edit(bankFile, viewerBank);
    value(bank, "lineEdit_3", "board-control", "02");
    value(bank, "lineEdit_2", "Previous edit", "9A");
    value(bank, "producer_bank", "3", "tmc-storage");
    value(bank, "previous_bank", "2", "board-control");
    grid(field(bank, "textBrowser").display, 110, 0xa7, 0x56);

    const auto named = edit(namedFile, {{"lineEdit_13", "1"}, {"lineEdit_17", "2150"}});
    value(named, "label_27", "6", "6");
    value(named, "label_35", "2400", "2400");
    expect(named.panelTextEdits.back().control == "lineEdit_13" && named.panelTextEdits.back().value == "1" &&
           field(named, "sampled_edits").display == "lineEdit_20 lineEdit_2 lineEdit_8 lineEdit_13",
           "Final named editor selects only its captured load-line getter");
    const auto applied = edit(applyFile, {{"lineEdit_17", "2400"}});
    value(applied, "tmc_readback", "EC page 3 registers 0x6E / 0x6F", "0x0180");
    value(applied, "tmc_slot_active", "0x0150", "0x0158");
    value(applied, "tmc_pending_mask", "0x20", "0x20");
    expect(field(applied, "tmc_slot_target").display == "0x0180" && applied.panelTextEdits.size() == 1,
           "One supplied interrupt leaves the requested TMC word queued");

    // Reopening an independent capture takes its own stored display and editor defaults.
    const auto pendingBank = open(wrx("b-linux-pending"));
    const auto completeBank = open(wrx("b-linux-full"));
    value(pendingBank, "grid_published", "false", "false");
    value(pendingBank, "lineEdit_2", "Previous edit", "7E");
    const std::string browser = "textBrowser";
    const auto &prior = field(pendingBank, browser);
    expect(prior.raw == "Previous display" && prior.display == field(completeBank, browser).display &&
           prior.display != field(bank, browser).display, "Linux prefix retains its own earlier full grid");
    grid(prior.display, 256, 0x11, 0x11);
    const auto fresh = edit(wrx("d-linux-opening"), {{"lineEdit_3", "03"}, {"lineEdit_2", "9A"}});
    const auto firstByte = edit(wrx("b-linux-full"), {{"lineEdit_3", field(fresh, "lineEdit_3").display},
                                                      {"lineEdit_2", field(fresh, "lineEdit_2").display}});
    value(firstByte, "lineEdit_2", "QLineEdit::setText", "A7");
    grid(field(firstByte, "textBrowser").display, 256, 0xa7, 0xa7);
    const auto pendingNamed = open(wrx("c-mc-pending"));
    value(pendingNamed, "label_14", "1132", "1117");
    expect(field(pendingNamed, "published_labels").display == "0" && !field(pendingNamed, "d1_6").visible &&
           pendingNamed.firstEnableReadback == -1, "Named pending capture retains its earlier visible readings");
    value(open(namedFile), "label_27", "4", "4");
    value(open(applyFile), "tmc_pending_mask", "0x20", "0x00");
    expect(field(open(viewFile), "lineEdit_2").display.empty(), "Reopened form used its original Value Hex");
    const auto service = open(wrx("a-service-1405"));
    value(service, "tmc_pending_mask", "0x30", "0x10");
    expect(field(service, "tmc_request_word").display == "0x0144" &&
           field(service, "tmc_slot_target").display == "0x0150", "Standalone request mirror and service target");
    const auto legacy = open(fixture("r6-wrx90-b-fch-pending"));
    expect(legacy.action == "mb2-bclk-refresh" && field(legacy, "d1_5").display == "144.125" &&
           !field(legacy, "d1_6").visible, "Legacy clock capture after 1405 and named actions");
}

struct Readout { const char *edit, *label, *initial, *sample; };
// Original PE constructor and shared publisher, also observed on the ELF publisher.
const std::array<Readout, 14> readouts{{
    {"lineEdit", "label_8", "Vcore0", "1045"}, {"lineEdit_2", "label_9", "VSOC", "1015"},
    {"lineEdit_3", "label_10", "VDDIO", "1125"}, {"lineEdit_4", "label_11", "1.8VPLL", "1780"},
    {"lineEdit_5", "label_12", "Vcore1", "1090"}, {"lineEdit_7", "label_14", "MC Volt", "1085"},
    {"lineEdit_12", "label_25", "C1V0", "1015"}, {"lineEdit_17", "label_35", "TMC", "2400"},
    {"lineEdit_20", "label_40", "TMC", "15"}, {"lineEdit_21", "label_42", "TMC", "10"},
    {"lineEdit_22", "label_47", "TMC", "25"}, {"lineEdit_23", "label_48", "TMC", "20"},
    {"lineEdit_8", "label_20", "VCore0 LL", "2"}, {"lineEdit_13", "label_27", "VCore1 LL", "4"}
}};

void publicationOrder() {
    const auto input = wrx("c-opening");
    const auto count = readouts.size();
    for (std::size_t completed = 0; completed <= count + 2; ++completed) {
        std::string next;
        if (completed < count) next = std::string("label/") + readouts[completed].label;
        else if (completed == count) next = "checkbox/read";
        else if (completed == count + 1) next = "checkbox/set";
        const auto result = open(next.empty() ? input : replaceOnce(input, "\"edits\": {}",
                                 "\"edits\": {}, \"stop_before\": \"" + next + "\""));
        expect(result.fields.size() >= count + 3 && result.panelTextEdits.size() == count + 2 &&
               result.fields[0].control == "d1_5" && result.fields[1].control == "d1_6" &&
               result.panelTextEdits[0].control == "d1_5" && result.panelTextEdits[1].control == "d1_6",
               "Clock controls precede named rows");
        for (std::size_t i = 0; i < count; ++i) {
            const auto &row = result.fields[i + 2];
            const auto &native = readouts[i];
            expect(row.control == native.label && row.raw == native.sample && row.visible &&
                   row.display == (i < completed ? native.sample : native.initial) &&
                   result.panelTextEdits[i + 2].control == native.edit,
                   std::string("Publication boundary ") + std::to_string(completed) + " at " + native.label);
        }
        const bool read = completed >= count + 1, set = completed == count + 2;
        expect(result.fields[count + 2].control == "checkBox" &&
               field(result, "published_labels").display == std::to_string(std::min(completed, count)) &&
               field(result, "enable_read_returned").display == (read ? "true" : "false") &&
               field(result, "checkbox_setter_returned").display == (set ? "true" : "false"),
               "Publication separates the fourteenth setter, Enable read, and checkbox setter");
        value(result, "checkBox", read ? "16" : "No current read return", set ? "false" : "Unobserved");
        expect(result.firstEnableReadback == (set ? 0 : -1), "Enable readback appeared before its setter");
    }
}
}

int main() {
    try {
        routes();
        switchCaptures();
        publicationOrder();
        std::cout << "accepted=" << accepted << " rejected=" << rejected << " assertions=" << checks << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
