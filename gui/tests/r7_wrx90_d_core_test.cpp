// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_wrx90_d.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>

using namespace octool::core;
namespace {
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
using Events = std::vector<std::string>;
using Op = EcramViewerOperation;
unsigned assertions = 0, accepted = 0, rejected = 0, nativeSessions = 0, nativeEvents = 0;
unsigned nativeControls = 0, timerViews = 0, typedAccepted = 0, typedRejected = 0;

void expect(bool yes, const std::string &message) {
    ++assertions;
    if (!yes) throw std::runtime_error(message);
}

std::string readFile(const std::string &path) {
    const std::string source = __FILE__;
    const auto directory = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream input(directory + "../../" + path, std::ios::binary);
    if (!input) throw std::runtime_error("Missing test input: " + path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::string fixture(const std::string &name) {
    return readFile("analysis/fixtures/r7-wrx90-d-" + name + ".json");
}

std::string replace(std::string text, const std::string &from, const std::string &to) {
    const auto position = text.find(from);
    if (position == std::string::npos) throw std::runtime_error("Missing input fragment: " + from);
    return text.replace(position, from.size(), to);
}

const BoardPanelField *findField(const BoardPanelResult &result, const std::string &name) {
    for (const auto &item : result.fields)
        if (item.control == name) return &item;
    return nullptr;
}

const BoardPanelField &field(const BoardPanelResult &result, const std::string &name) {
    const auto *item = findField(result, name);
    if (!item) throw std::runtime_error("Missing viewer output: " + name);
    return *item;
}

BoardPanelResult valid(const std::string &input, const Edits *edits = nullptr) {
    auto result = edits ? simulateBoardPanelEdit(input, *edits) : decodeBoardPanelCapture(input);
    expect(result.error == 0 && result.board == "wrx90e" && result.panel == "rw_ecram" &&
           result.action == "ecram-viewer-lifecycle", "Viewer capture failed: " + result.detail);
    ++accepted;
    return result;
}

void invalid(const std::string &input, const Edits *edits = nullptr) {
    const auto result = edits ? simulateBoardPanelEdit(input, *edits) : decodeBoardPanelCapture(input);
    expect(result.error != 0 && result.fields.empty() && result.panelTextEdits.empty(), "Invalid viewer capture was published");
    ++rejected;
}

const std::string openWindow = R"({"op":"open"})";
const std::string editFirst = R"({"op":"edit","window":1,"fields":{"lineEdit_3":"2","lineEdit":"10","lineEdit_2":"9A"}})";
std::string at(unsigned ms) {
    return R"({"op":"advance","to_ms":)" + std::to_string(ms) + "}";
}
std::string event(const std::string &op, unsigned window) {
    return R"({"op":")" + op + R"(","window":)" + std::to_string(window) + "}";
}
void closeAndDelete(Events &events, unsigned window) {
    events.push_back(event("close", window));
    events.push_back(event("delete", window));
}

std::string capture(bool windows, unsigned view, const Events &events) {
    std::string result = R"({"schema":1,"board":"wrx90e","pci_vendor":4130,"dmi_product":"Pro WS WRX90E-SAGE SE","action":"ecram-viewer-lifecycle","inputs":{"original_os":")";
    result += windows ? "windows" : "linux";
    result += R"(","view_window":)" + std::to_string(view) + R"(,"events":[)";
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (i) result += ',';
        result += events[i];
    }
    return result + "]}}";
}

Events originalSequence(const std::string &name) {
    Events result{openWindow, event("other-timer", 1), at(1999)};
    if (name == "close-before-first-timeout") {
        closeAndDelete(result, 1);
        result.insert(result.end(), {at(2000), openWindow, at(3999)});
        closeAndDelete(result, 2);
        result.push_back(at(8000));
    } else {
        result.insert(result.end(), {at(2000), editFirst});
        if (name == "close-reopen") {
            result.push_back(at(4000));
            closeAndDelete(result, 1);
            result.insert(result.end(), {at(8000), openWindow, at(10000)});
            closeAndDelete(result, 2);
            result.push_back(at(14000));
        } else {
            expect(name == "two-windows", "Unrecognized original schedule");
            result.insert(result.end(), {at(2750), openWindow, at(4000), at(4750)});
            closeAndDelete(result, 1);
            result.push_back(at(6750));
            closeAndDelete(result, 2);
            result.push_back(at(10750));
        }
    }
    return result;
}

std::string nativeEvent(const Json &row) {
    const auto &cells = row.items;
    const auto &op = cells.at(1).text;
    std::string line = cells.at(0).text + " " + op;
    // The product omits heap allocation sizes, edited strings and redundant
    // worker gate arguments from its event log. The widgets/flags are tested separately.
    if (op == "constructTopLevel" || op == "releaseTimer" || op == "releaseUi" ||
        op == "releaseWindow" || op == "editFieldsInQtModel" || op == "readerAtSweep" ||
        op == "readerReturnedWithoutSweep") return line;
    for (std::size_t i = 2; i < cells.size(); ++i) line += " " + cells[i].text;
    return line;
}

void compareOpening(const Json &form, bool windows) {
    const auto result = valid(capture(windows, 1, {openWindow}));
    const auto &size = form.at("size").items;
    expect(field(result, "windowTitle").display == form.at("title").text, "Original window title");
    expect(field(result, "form_size").display == size.at(0).text + " x " + size.at(1).text, "Original form dimensions");
    expect(field(result, "first_value_armed").display == form.at("first_value_armed").text, "Original first-value gate");
    const auto first = std::find_if(result.fields.begin(), result.fields.end(), [](const BoardPanelField &f) {
        return f.control == "lineEdit_2";
    });
    auto child = first;
    for (const auto &row : form.at("controls").items) {
        const auto &g = row.at("geometry").items;
        const auto raw = row.at("type").text + " (" + g.at(0).text + "," + g.at(1).text + " " +
                         g.at(2).text + "x" + g.at(3).text + ")";
        expect(child != result.fields.end() && child->control == row.at("name").text && child->visible,
               "Original visible child and form-slot order");
        expect(child->raw == raw && child->display == (row.has("text") ? row.at("text").text : ""), "Original child layout/text");
        const bool hasSize = row.has("font") && row.at("font").has("fontPoints");
        expect(field(result, "font_points").display == (hasSize ? row.at("font").at("fontPoints").text : "inherited"),
               "Original child font point size");
        if (row.at("name").text == "textBrowser") {
            expect(field(result, "browser_font").display == row.at("font").at("fontFamily").text, "Original browser font family");
            expect(field(result, "scrollbar_policies").raw == row.at("scrollVertical").text + "," + row.at("scrollHorizontal").text,
                   "Original browser scroll policies");
        }
        ++child;
        ++nativeControls;
    }
    expect(std::to_string(child - first) == form.at("children_shown_with_parent").text, "Original shown child count");
}

void compareOriginals() {
    const auto text = readFile("docs/validation/r7-wrx90-d-rea.json");
    const auto report = capture_json::Parser(text, 131072, 20000).parse();
    for (bool windows : {false, true}) {
        const auto &source = report.at("results").at(windows ? "pe" : "elf");
        compareOpening(source.at("opening_form"), windows);
        for (const auto &scenario : source.at("scenarios").items) {
            const auto events = originalSequence(scenario.at("name").text);
            const auto first = valid(capture(windows, 1, events));
            const auto second = valid(capture(windows, 2, events));
            std::istringstream observed(field(first, "lifecycle_trace").display);
            std::string line;
            for (const auto &row : scenario.at("events").items) {
                const auto expected = nativeEvent(row);
                expect(bool(std::getline(observed, line)) && line == expected, "Native lifecycle event: " + expected + " / " + line);
                ++nativeEvents;
            }
            expect(!std::getline(observed, line) && field(first, "lifecycle_trace").display == field(second, "lifecycle_trace").display,
                   "Unexpected extra event or window-dependent trace");
            const auto &ticks = scenario.at("ticks").items;
            expect(field(first, "timer_callbacks").display == ticks.at(0).text &&
                   field(second, "timer_callbacks").display == ticks.at(1).text, "Original per-window refresh count");
            expect(field(second, "clock_ms").display == scenario.at("final_simulated_ms").text &&
                   field(second, "window_state").display == "destroyed" && field(second, "timer_active").display == "false",
                   "Original final clock and teardown");
            ++nativeSessions;
        }
    }
}

void checkEdits(const BoardPanelResult &result, const std::string &bank, const std::string &offset, const std::string &value) {
    const std::string names[] = {"lineEdit_3", "lineEdit", "lineEdit_2"};
    const std::string expected[] = {bank, offset, value};
    expect(result.panelTextEdits.size() == 3, "Expected the three editable widget texts");
    for (unsigned i = 0; i < 3; ++i)
        expect(result.panelTextEdits[i].control == names[i] && result.panelTextEdits[i].value == expected[i] &&
               field(result, names[i]).display == expected[i], "Selected viewer text: " + names[i]);
}

void sampleViews() {
    const auto linuxForm = fixture("linux-opening"), reopened = fixture("windows-reopen"), overlap = fixture("windows-overlap");
    const auto original = valid(linuxForm);
    checkEdits(original, "0", "", "");
    expect(field(original, "timer_parent").display == "viewer" && field(original, "reader_state").display == "absent" &&
           !findField(original, "reader_complete"), "Linux has a parented timer and no reader flag");
    const Edits edits{{"lineEdit_3", "02"}, {"lineEdit", "0F"}, {"lineEdit_2", "fA"}};
    const auto edited = valid(linuxForm, &edits);
    checkEdits(edited, "02", "0F", "fA");
    expect(field(original, "lifecycle_trace").display == field(edited, "lifecycle_trace").display, "Text override dispatched a new event");
    const auto second = valid(reopened);
    checkEdits(second, "0", "", "");
    expect(field(second, "reader_run").raw == "0" && field(second, "reader_complete").raw == "1" &&
           field(second, "reader_state").display == "returned-without-sweep" && field(second, "timer_parent").display == "unparented" &&
           field(second, "last_timeout_ms").display == "10000" && field(second, "timer_callbacks").display == "1",
           "Reopened Windows viewer has a fresh form and timer with a stopped reader");
    const auto earlier = valid(replace(reopened, "\"view_window\": 2", "\"view_window\": 1"));
    expect(earlier.panelTextEdits.empty() && !field(earlier, "lineEdit_3").visible &&
           field(earlier, "lineEdit_3").display == "2" && field(earlier, "lineEdit").display == "10" &&
           field(earlier, "lineEdit_2").display == "9A", "Closed view retains captured history");
    const auto survivor = valid(overlap);
    checkEdits(survivor, "0", "", "");
    checkEdits(valid(overlap, &edits), "02", "0F", "fA");
    expect(field(survivor, "reader_state").display == "finished-after-sweep" && field(survivor, "timer_active").display == "true" &&
           field(survivor, "last_timeout_ms").display == "6750" && field(survivor, "timer_callbacks").display == "2",
           "Surviving Windows viewer stopped its reader and kept its timer");
    for (bool windows : {false, true}) {
        const auto pending = valid(capture(windows, 1, {openWindow, event("close", 1)}));
        expect(field(pending, "window_state").display == "delete-pending" && field(pending, "timer_active").display == "true" &&
               !field(pending, "pushButton_2").visible && pending.panelTextEdits.empty(), "Accepted close precedes timer destruction");
        if (windows) expect(field(pending, "reader_run").raw == "1" && field(pending, "reader_complete").raw == "0",
                            "The empty close handler changed the reader gate");
        const auto delayed = valid(capture(windows, 1, {openWindow, event("close", 1), at(2000), event("delete", 1), at(6000)}));
        expect(field(delayed, "timer_callbacks").display == "1" && field(delayed, "last_timeout_ms").display == "2000",
               "Explicit mock deletion boundary and subsequent cancellation");
    }
}

void timerBoundaries() {
    for (bool windows : {false, true})
        for (unsigned offset : {0u, 1u, 1999u, 2000u, 2001u, 2750u})
            for (unsigned delta : {0u, 1u, 1999u, 2000u, 2001u, 3999u, 4000u})
                for (unsigned id : {1u, 2u}) {
                    const auto deadline = offset + delta;
                    const auto result = valid(capture(windows, id, {openWindow, at(offset), openWindow, event("other-timer", id), at(deadline)}));
                    const unsigned start = id == 1 ? 0 : offset;
                    const unsigned ticks = (deadline - start) / 2000u;
                    expect(field(result, "timer_callbacks").display == std::to_string(ticks), "Independent timer count at deadline");
                    expect(field(result, "last_timeout_ms").display == (ticks ? std::to_string(start + ticks * 2000u) : ""),
                           "Independent last deadline, including foreign timer event");
                    ++timerViews;
                }
}

void rejects() {
    const auto initial = capture(false, 1, {openWindow});
    invalid(replace(initial, "wrx90e", "trx50"));
    invalid(replace(replace(initial, "wrx90e", "trx50"), "WRX90E", "TRX50"));
    invalid(replace(initial, "4130", "32902"));
    invalid(replace(initial, "WRX90E", "wrx90e"));
    invalid(replace(initial, "linux", "other"));
    invalid(replace(initial, "\"original_os\":", "\"extra\":0,\"original_os\":"));
    invalid(replace(initial, "\"events\":[", "\"events\":[null,"));
    invalid(replace(initial, "\"view_window\":1", "\"view_window\":1.5"));
    invalid(capture(false, 1, {}));
    invalid(capture(false, 0, {openWindow}));
    invalid(capture(false, 2, {openWindow}));
    invalid(capture(false, 1, {event("open", 1)}));
    invalid(capture(false, 1, {openWindow, at(60001)}));
    invalid(capture(false, 1, {openWindow, at(50), at(49)}));
    invalid(capture(false, 1, {openWindow, R"({"op":"advance","to_ms":-1})"}));
    invalid(capture(false, 1, {openWindow, R"({"op":"advance","to_ms":1.5})"}));
    invalid(capture(false, 1, {openWindow, event("write", 1)}));
    invalid(capture(false, 1, {openWindow, event("close", 2)}));
    invalid(capture(false, 1, {openWindow, event("delete", 1)}));
    invalid(capture(false, 1, {openWindow, event("close", 1), event("close", 1)}));
    invalid(capture(false, 1, {openWindow, event("close", 1), event("delete", 1), event("delete", 1)}));
    invalid(capture(false, 1, {openWindow, event("close", 1), event("delete", 1), event("other-timer", 1)}));
    invalid(capture(false, 1, {openWindow, R"({"op":"edit","window":1,"fields":{}})"}));
    invalid(capture(false, 1, {openWindow, R"({"op":"edit","window":1,"fields":{"lineEdit":3}})"}));
    invalid(capture(false, 1, {openWindow, R"({"op":"edit","window":1,"fields":{"pushButton_2":"Write"}})"}));
    invalid(capture(false, 1, {openWindow, event("close", 1), editFirst}));
    const Edits button{{"pushButton_2", "Write"}}, large{{"lineEdit", std::string(BoardPanelCaptureMaxBytes + 1, 'A')}};
    invalid(initial, &button);
    invalid(initial, &large);
    const Edits hidden{{"lineEdit", "12"}};
    invalid(capture(false, 1, {openWindow, event("close", 1)}), &hidden);
    Events maximum(16, openWindow);
    maximum.resize(127, event("other-timer", 16));
    maximum.push_back(at(60000));
    expect(field(valid(capture(false, 16, maximum)), "timer_callbacks").display == "30", "Bounds permit a complete maximum schedule");
    maximum.push_back(at(60000));
    invalid(capture(false, 16, maximum));
    invalid(capture(false, 1, Events(17, openWindow)));
    checkEdits(valid(initial), "0", "", "");
}

void typedInterface() {
    const std::vector<EcramViewerEvent> events{{Op::Open, 0, 0, {}}, {Op::Edit, 1, 0, {{"lineEdit", "9A"}}},
        {Op::Advance, 0, 2000, {}}, {Op::Close, 1, 0, {}}, {Op::Delete, 1, 0, {}}, {Op::Open, 0, 0, {}}};
    BoardPanelResult result;
    replayEcramViewerLifecycle(EcramViewerEdition::Windows, events, 2, result);
    expect(field(result, "reader_state").display == "returned-without-sweep" && field(result, "timer_callbacks").display == "0",
           "Typed lifecycle replay");
    checkEdits(result, "0", "", "");
    ++typedAccepted;
    const auto previousTrace = field(result, "lifecycle_trace").display;
    bool badSelection = false;
    try { replayEcramViewerLifecycle(EcramViewerEdition::Linux, events, 0, result); }
    catch (const std::invalid_argument &) { badSelection = true; }
    expect(badSelection && field(result, "lifecycle_trace").display == previousTrace, "Invalid retry replaced the preceding typed view");
    ++typedRejected;
    replayEcramViewerLifecycle(EcramViewerEdition::Linux, events, 1, result);
    expect(result.panelTextEdits.empty() && field(result, "window_state").display == "destroyed" && !findField(result, "reader_run"),
           "Valid typed retry left the preceding Windows view in the result");
    ++typedAccepted;
    const std::vector<EcramViewerEvent> bad[] = {
        {{Op::Open, 1, 0, {}}}, {{Op::Open, 0, 1, {}}}, {{Op::Open, 0, 0, {{"lineEdit", "1"}}}},
        {{Op::Open, 0, 0, {}}, {Op::Edit, 1, 0, {{"other", "1"}}}},
        {{Op::Open, 0, 0, {}}, {Op::Advance, 1, 2000, {}}}
    };
    for (const auto &invalidInput : bad) {
        BoardPanelResult rejectedResult;
        bool caught = false;
        try { replayEcramViewerLifecycle(EcramViewerEdition::Linux, invalidInput, 1, rejectedResult); }
        catch (const std::invalid_argument &) { caught = true; }
        expect(caught && rejectedResult.fields.empty() && rejectedResult.panelTextEdits.empty(), "Invalid typed lifecycle left partial state");
        ++typedRejected;
    }
}
}

int main() {
    try {
        compareOriginals();
        sampleViews();
        timerBoundaries();
        rejects();
        typedInterface();
        std::cout << "public_accepted=" << accepted << " public_rejected=" << rejected << " typed_accepted=" << typedAccepted
                  << " typed_rejected=" << typedRejected << " original_sessions=" << nativeSessions
                  << " original_event_rows=" << nativeEvents << " original_child_rows=" << nativeControls
                  << " timer_deadline_views=" << timerViews << " assertions=" << assertions << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
