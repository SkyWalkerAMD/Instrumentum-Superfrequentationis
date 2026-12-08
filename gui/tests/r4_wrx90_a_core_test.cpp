// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include <algorithm>
#include <cassert>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>

using namespace octool::core;

namespace {
const std::string captureStart =
    R"({"schema":1,"board":"wrx90e","pci_vendor":4130,"dmi_product":"Pro WS WRX90E-SAGE SE",)"
    R"("action":"first-apply","inputs":{"ec_selector0":[1,2,1,0,7],)"
    R"("enable_ec":{"58":49,"5c":255,"59":68,"5d":160},"ec_tmc":[165,90],"checked":false,"edits":{})";

BoardPanelResult apply(const char *edit, const std::string &extra = "") {
    Tr5FirstEdits overrides;
    overrides.fields["lineEdit_17"] = edit;
    overrides.readTmcGrid = 1;
    const auto result = simulateBoardFirstEdit(captureStart + extra + "}}", overrides);
    assert(!result.error && result.panel == "tr5_mb2" && result.tmcState.available);
    assert(result.firstEdits.fields.at("lineEdit_17") == edit);
    return result;
}

const BoardPanelField &field(const BoardPanelResult &result, const std::string &name) {
    const auto found = std::find_if(result.fields.begin(), result.fields.end(),
        [&](const BoardPanelField &value) { return value.control == name; });
    assert(found != result.fields.end());
    return *found;
}

void checkPanel(const BoardPanelResult &result) {
    // legacy_quirk: refresh at 0x9cdd7f supplies immediate 2400 even when
    // the edit, the stored EC bytes and the independently read cells disagree.
    const auto &label = field(result, "label_35");
    assert(label.raw == "refresh constant 0x0960" && label.display == "2400");
    // legacy_quirk: the original Apply shows this notice even after rejected writes.
    assert(field(result, "pushButton").display == "Applied!");
}

struct EditCase {
    const char *input;
    unsigned word;
    const char *high, *low;
};

const EditCase editCases[] = {
    {"2399", 0x017f, "0x01", "0x7F"}, {"2400", 0x0180, "0x01", "0x80"},
    {"2406", 0x0180, "0x01", "0x80"}, {"2407", 0x0181, "0x01", "0x81"},
    // Only BH and BL are sent. The next full 16-bit period starts at 409600.
    {"409599", 0xffff, "0xFF", "0xFF"}, {"409600", 0, "0x00", "0x00"},
    {"412000", 0x0180, "0x01", "0x80"}, {"0", 0, "0x00", "0x00"},
    {"invalid", 0, "0x00", "0x00"}, {"4294967296", 0, "0x00", "0x00"},
    {"", 0xa55a, "0xA5", "0x5A"}
};

void checkEncoding(const EditCase &test) {
    const auto result = apply(test.input);
    const auto &state = result.tmcState;
    const bool wrote = test.input[0] != '\0';
    assert(state.initialWord == 0xa55a && state.requested == wrote);
    if (wrote) assert(state.requestedWord == test.word && state.highAccepted && state.lowAccepted);
    assert(state.storedWord == test.word && state.gridRead);
    assert(state.gridHighText == test.high && state.gridLowText == test.low);
    checkPanel(result);
}

struct ReadCase {
    const char *extra;
    unsigned stored;
    bool highAccepted, lowAccepted;
};

const ReadCase readCases[] = {
    {R"(,"reject_tmc_writes":[110])", 0xa580, false, true},
    {R"(,"reject_tmc_writes":[111])", 0x015a, true, false},
    {R"(,"reject_tmc_writes":[110,111])", 0xa55a, false, false}
};

void checkIndependentRead(const ReadCase &test) {
    // The captured EC replies deliberately reverse the requested bytes and
    // differ from every simulated storage outcome. Their physical unit is unknown.
    const auto result = apply("412000", std::string(test.extra) + R"(,"tmc_grid_bytes":[128,1])");
    const auto &state = result.tmcState;
    assert(state.requested && state.requestedWord == 0x0180 && state.storedWord == test.stored);
    assert(state.highAccepted == test.highAccepted && state.lowAccepted == test.lowAccepted);
    assert(state.gridRead && state.gridHighText == "0x80" && state.gridLowText == "0x01");
    checkPanel(result);
}

std::string profile(unsigned lower = 383, unsigned upper = 385, unsigned active = 381,
                    unsigned queued = 0x1234, unsigned pending = 1, unsigned flags = 2,
                    int calls = -1) {
    std::ostringstream value;
    value << R"(,"tmc_firmware_1405":{"lower_word":)" << lower << R"(,"upper_word":)" << upper
          << R"(,"active_word":)" << active << R"(,"queued_word":)" << queued
          << R"(,"pending_mask":)" << pending << R"(,"service_flags":)" << flags;
    if (calls >= 0) value << R"(,"slot5_service_calls":)" << calls;
    return value.str() + "}";
}

std::string hexText(unsigned value, unsigned width) {
    std::ostringstream text;
    text << "0x" << std::uppercase << std::hex << std::setfill('0') << std::setw(width) << value;
    return text.str();
}

void checkFirmware(const BoardPanelResult &result, const char *decision, unsigned stored, unsigned active,
                   unsigned queued, unsigned pending, unsigned flags) {
    assert(field(result, "tmc_firmware_1405.slot5").display == decision);
    assert(result.tmcState.storedWord == stored);
    assert(field(result, "tmc_firmware_1405.active").display == hexText(active, 4));
    assert(field(result, "tmc_firmware_1405.queued").display == hexText(queued, 4));
    assert(field(result, "tmc_firmware_1405.pending").display == hexText(pending, 2));
    assert(field(result, "tmc_firmware_1405.flags").display == hexText(flags, 2));
    checkPanel(result);
}

struct FirmwareCase {
    const char *text, *extra, *decision;
    unsigned stored, queued, pending, flags;
};
const FirmwareCase firmwareCases[] = {
    {"2399", "", "Queued", 383, 383, 0x21, 0x12},
    {"412000", "", "Queued", 384, 384, 0x21, 0x12},
    {"2407", "", "Queued", 385, 385, 0x21, 0x12},
    {"2393", "", "Outside bounds, restored active word", 381, 0x1234, 1, 2},
    {"2413", "", "Outside bounds, restored active word", 381, 0x1234, 1, 2},
    {"2400", R"(,"reject_tmc_writes":[110])", "Outside bounds, restored active word", 381, 0x1234, 1, 2},
    {"2400", R"(,"reject_tmc_writes":[111])", "No low-byte write accepted", 0x015a, 0x1234, 1, 2},
    {"2400", R"(,"reject_tmc_writes":[110,111])", "No low-byte write accepted", 0xa55a, 0x1234, 1, 2},
    {"", "", "No low-byte write accepted", 0xa55a, 0x1234, 1, 2}
};

void checkConsumer(const FirmwareCase &test) {
    const auto result = apply(test.text, profile() + test.extra);
    checkFirmware(result, test.decision, test.stored, 381, test.queued, test.pending, test.flags);
    assert(result.tmcState.gridRead && result.tmcState.gridHighText == hexText(test.stored >> 8, 2));
    assert(result.tmcState.gridLowText == hexText(test.stored & 255, 2));
}

void checkEdgeObservations() {
    const auto equal = apply("2400", profile(383, 385, 384, 0x0123, 0x20, 0x10));
    checkFirmware(equal, "Matches active word", 384, 384, 0x0123, 0x20, 0x10);
    const auto stillQueued = apply("2400", profile(383, 385, 384, 0x0123, 0x20, 0x10, 1));
    checkFirmware(stillQueued, "Matches active word", 384, 376, 0x0123, 0x20, 0x10);
    const auto inverted = apply("2400", profile(385, 383, 384));
    checkFirmware(inverted, "Outside bounds, restored active word", 384, 384, 0x1234, 1, 2);
    const auto read = apply("409600", profile() + R"(,"tmc_grid_bytes":[128,1])");
    assert(read.tmcState.storedWord == 381 && read.tmcState.gridRead);
    assert(read.tmcState.gridHighText == "0x80" && read.tmcState.gridLowText == "0x01");
    const auto waiting = apply("409600", profile() + R"(,"tmc_grid_wait_at":112)");
    assert(waiting.tmcState.storedWord == 381 && !waiting.tmcState.gridRead);
    assert(waiting.tmcState.gridHighText.empty() && waiting.tmcState.gridLowText.empty());
}

void checkForeignProfile() {
    std::string wrong = captureStart + profile() + "}}";
    wrong.replace(wrong.find("wrx90e"), 6, "trx50");
    wrong.replace(wrong.find("WRX90E"), 6, "TRX50");
    const auto rejected = decodeBoardPanelCapture(wrong);
    assert(rejected.error && rejected.fields.empty() && !rejected.tmcState.available);
}

const char *const otherProducts[] = {
    "Pro WS WRX90EX-SAGE SE", "WRX90E / TRX50", "TRX50 / WRX90E", "Pro WS WRX90E-SAGE SE Rev 2"
};

void checkHostAndFirmwareProduct(const char *product) {
    const std::string verifiedProduct = "Pro WS WRX90E-SAGE SE";
    auto input = captureStart;
    input.replace(input.find(verifiedProduct), verifiedProduct.size(), product);
    const auto host = decodeBoardPanelCapture(input + "}}");
    assert(!host.error && host.board == "wrx90e" && host.panel == "tr5_mb2" && host.tmcState.available);
    const auto firmware = decodeBoardPanelCapture(input + profile() + "}}");
    assert(firmware.error && firmware.fields.empty() && !firmware.tmcState.available);
    assert(firmware.detail.find(verifiedProduct) != std::string::npos);
}

struct ServiceCase {
    unsigned active, target, pending, flags;
    int calls;
    unsigned next, nextPending, nextFlags;
};
const ServiceCase serviceCases[] = {
    {0x0100, 0x0108, 0x20, 0x52, 1, 0x0108, 0, 0x42},
    {0x0100, 0x0109, 0x20, 0x52, 1, 0x0108, 0x20, 0x52},
    {0x0100, 0x0109, 0x20, 0x52, 2, 0x0109, 0, 0x42},
    {0x0109, 0x0100, 0x20, 0x42, 1, 0x0101, 0x20, 0x42},
    {0x0109, 0x0100, 0x20, 0x52, 2, 0x0100, 0, 0x42},
    {0x0100, 0x0100, 0x20, 0x52, 1, 0x0100, 0, 0x42},
    {0x0100, 0x0109, 0, 0x52, 200, 0x0100, 0, 0x52},
    {0xfffe, 0xffff, 0x20, 0x10, 1, 0xffff, 0, 0},
    {0x0001, 0x0000, 0x20, 0x10, 1, 0, 0, 0},
    {0, 0xffff, 0x20, 0x10, 8191, 0xfff8, 0x20, 0x10},
    {0xffff, 0, 0x20, 0x10, 8192, 0, 0, 0}
};

void checkService(const ServiceCase &test) {
    const auto result = apply("", profile(0, 65535, test.active, test.target, test.pending, test.flags, test.calls));
    checkFirmware(result, "No low-byte write accepted", 0xa55a, test.next, test.target,
                  test.nextPending, test.nextFlags);
    assert(result.tmcState.gridRead && result.tmcState.gridHighText == "0xA5" && result.tmcState.gridLowText == "0x5A");
}

void checkInputAndService() {
    const auto queued = apply("412000", profile(383, 385, 368, 4660, 0, 2, 1));
    checkFirmware(queued, "Queued", 384, 376, 384, 32, 18);
    assert(queued.tmcState.gridRead && queued.tmcState.gridLowText == "0x80");
    const auto rejected = apply("409600", profile(383, 385, 368, 384, 0x20, 0x12, 2));
    checkFirmware(rejected, "Outside bounds, restored active word", 368, 384, 384, 0, 2);
    assert(rejected.tmcState.gridRead && rejected.tmcState.gridLowText == "0x70");
}

void checkInvalidProfile(const std::string &value) {
    const auto rejected = decodeBoardPanelCapture(captureStart + value + "}}");
    assert(rejected.error && rejected.fields.empty() && !rejected.tmcState.available);
}
}

int main() {
    for (const auto &test : editCases) checkEncoding(test);
    for (const auto &test : readCases) checkIndependentRead(test);
    for (const auto &test : firmwareCases) checkConsumer(test);
    checkEdgeObservations();
    checkForeignProfile();
    for (const char *product : otherProducts) checkHostAndFirmwareProduct(product);
    for (const auto &test : serviceCases) checkService(test);
    checkInputAndService();
    const std::string invalid[] = {profile(0, 65536), profile(0, 65535, 0, 0, 0x21, 0x10, 1),
        R"(,"tmc_firmware_1405":{})", R"(,"tmc_firmware_1405":[])"};
    for (const auto &value : invalid) checkInvalidProfile(value);
    std::cout << "WRX90E TMC host cases passed: "
              << sizeof(editCases) / sizeof(editCases[0]) + sizeof(readCases) / sizeof(readCases[0]) << '\n'
              << "WRX90E TMC firmware cases passed: " << sizeof(firmwareCases) / sizeof(firmwareCases[0])
                 + sizeof(serviceCases) / sizeof(serviceCases[0]) + sizeof(invalid) / sizeof(invalid[0])
                 + sizeof(otherProducts) / sizeof(otherProducts[0]) + 8 << '\n';
}
