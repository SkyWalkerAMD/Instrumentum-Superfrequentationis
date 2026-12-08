// SPDX-License-Identifier: GPL-2.0-only
#include "r5_w790_b.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <sstream>

using namespace octool::core;
namespace {
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
const char *const edits[] = {"lineEdit_20", "lineEdit_21", "lineEdit_22", "lineEdit_23"};
const char *const labels[] = {"label_44", "label_45", "label_46", "label_47"};
const char *const captions[] = {"FAON LL", "EHV LL", "FAON OCP", "EHV OCP"};
unsigned valid = 0, invalid = 0;

void expect(bool predicate, const char *message) {
    if (!predicate) throw std::runtime_error(message);
}
Json parse(const std::string &text) { return capture_json::Parser(text, BoardPanelCaptureMaxBytes).parse(); }
Json number(unsigned value) { Json j; j.kind = Json::Number; j.text = std::to_string(value); return j; }
Json block(unsigned start, unsigned length) {
    Json j;
    j.kind = Json::Array;
    for (unsigned i = 0; i < length; ++i) j.items.push_back(number((start + i) & 255));
    return j;
}
Json accepts(unsigned rejects, unsigned slots) {
    Json j;
    j.kind = Json::Array;
    for (unsigned i = 0; i < slots; ++i) j.items.push_back(parse((rejects & (1u << i)) ? "false" : "true"));
    return j;
}
Json capture() {
    auto in = parse(R"({
        "edits":{"lineEdit_20":"4","lineEdit_21":"7","lineEdit_22":"701","lineEdit_23":"802"},
        "prior_labels":{"label_44":"2","label_45":"5","label_46":"81","label_47":"82"},
        "device":{"address":188,"initial_page":1,"loadline_words":[51610,51260],"ocp_words":[41251,62550],
                  "f2_by_page":[[],[]]}})");
    auto &pages = in.members["device"].members["f2_by_page"].items;
    pages[0] = block(0, 20);
    pages[1] = block(64, 20);
    return in;
}
BoardPanelResult run(const Json &in, const Edits *overrideEdits = nullptr,
                     const char *board = "w790", const char *action = "faon-ehv-combined-apply") {
    BoardPanelResult result;
    result.board = board;
    result.action = action;
    result.w790PanelEdits = decodeW790CombinedApply(in, result, overrideEdits);
    expect(result.error == 0 && result.panel == "w790_mb", "Wrong combined Apply panel");
    return result;
}
const BoardPanelField *find(const BoardPanelResult &r, const std::string &id) {
    for (const auto &field : r.fields) if (field.control == id) return &field;
    return nullptr;
}
const BoardPanelField &get(const BoardPanelResult &r, const std::string &id) {
    const auto *field = find(r, id);
    expect(field != nullptr, "Expected field missing");
    return *field;
}
void display(const BoardPanelResult &r, const std::array<std::string, 4> &expected) {
    for (unsigned i = 0; i < expected.size(); ++i)
        expect(get(r, labels[i]).display == expected[i], "Unexpected displayed label");
}
std::string hex(unsigned value, unsigned width) {
    std::ostringstream stream;
    stream << std::hex << std::setfill('0') << std::setw(static_cast<int>(width)) << value;
    return stream.str();
}

void simulatedCases() {
    for (unsigned mask = 0; mask < 32; ++mask) {
        auto in = capture();
        in.members["device"].members["write_accepts"] = accepts(mask, 5);
        const auto r = run(in);
        display(r, {{(mask & 4) ? ((mask & 2) ? "1" : "4") : "7", "8",
                     (mask & 8) ? "291" : "701", (mask & 16) ? "1110" : "802"}});
        expect(get(r, "pushButton_2").display == "Applied!", "Discarded write suppressed the notice");
        expect((get(r, "simulated_page_0").raw.find("607060aa") != std::string::npos) == !(mask & 1),
               "F2 persistence followed a different helper's acceptance");
        ++valid;
    }
    for (unsigned page = 0; page < 2; ++page) for (unsigned n = 0; n <= 21; ++n) {
        auto in = capture();
        auto &dev = in.members["device"].members;
        dev["select_accepts"] = accepts(page, 10);
        dev["f2_by_page"].items[page] = block(64 * page, n);
        const auto r = run(in);
        if (n < 14) {
            display(r, {{"2", "5", "81", "82"}});
            expect(!find(r, "pushButton_2") && !find(r, "lineEdit_23"), "Short F2 reached a later edit or notice");
            expect(get(r, "f2_range_error").display == "Index " + std::to_string(std::max(10u, n)),
                   "Wrong short F2 exception index");
        } else {
            display(r, {{"7", "8", "701", "802"}});
            expect(r.fields.at(1).raw.find("count=20 bytes=" + std::to_string(n) + " ") != std::string::npos,
                   "Declared and actual F2 lengths aliased");
            expect(get(r, "simulated_page_" + std::to_string(page)).raw.find("607060aa") != std::string::npos,
                   "The F2 patch missed the retained page");
        }
        ++valid;
    }
    for (unsigned n = 0; n <= 4; ++n) {
        auto in = capture();
        in.members["refresh_words_returned"] = number(n);
        const auto r = run(in);
        expect(get(r, "pushButton_2").display == "Applied!", "A refresh cutoff suppressed the earlier notice");
        if (n < 4) {
            display(r, {{"2", "5", "81", "82"}});
            expect(get(r, "refresh_wait").label == std::string(captions[n]) + " read", "Wrong incomplete read");
            unsigned completed = 0;
            for (const auto &f : r.fields) if (f.control == "refresh_read") ++completed;
            expect(completed == n, "Wrong number of buffered words");
        } else display(r, {{"7", "8", "701", "802"}});
        ++valid;
    }
    auto in = capture();
    in.members["device"].members.erase("f2_by_page");
    in.members["device"].members.erase("initial_page");
    // An empty FAON edit omits the F2 transfer. A rejected EHV first select is
    // followed by its independent successful page-0 select before any data transfer.
    in.members["device"].members["select_accepts"] = accepts(4, 10);
    const Edits overrideEdits{{edits[0], ""}, {edits[2], "3072"}, {edits[3], "-7"}};
    const auto overrideResult = run(in, &overrideEdits);
    display(overrideResult, {{"7", "8", "3071", "0"}});
    expect(overrideResult.w790PanelEdits.at(edits[0]).empty(), "Edited text was lost");
    ++valid;
    in.members["edits"].members[edits[0]].text.clear();
    in.members.erase("prior_labels");
    in.members["refresh_words_returned"] = number(0);
    const auto missing = run(in);
    expect(!find(missing, labels[0]) && find(missing, "refresh_wait"), "Invented an unavailable prior label");
    ++valid;
}

void reject(const Json &in, const Edits *overrideEdits = nullptr, const char *board = "w790",
            const char *action = "faon-ehv-combined-apply") {
    try { run(in, overrideEdits, board, action); }
    catch (const std::invalid_argument &) { ++invalid; return; }
    throw std::runtime_error("Malformed combined Apply capture accepted");
}
void invalidCases() {
    struct Bad { const char *key, *value; };
    const Bad devices[] = {
        {"address", "190"}, {"initial_page", "2"}, {"loadline_words", "[1]"}, {"ocp_words", "[0,65536]"},
        {"f2_by_page", "[null,null]"}, {"f2_by_page", "[[],[256]]"}, {"f2_by_page", "[1,[]]"},
        {"f2_by_page", "[[]]"}, {"select_accepts", "[true]"}, {"write_accepts", "[1,true,true,true,true]"},
        {"unknown", "0"}
    };
    for (const auto &bad : devices) {
        auto in = capture();
        in.members["device"].members[bad.key] = parse(bad.value);
        reject(in);
    }
    auto in = capture();
    in.members["device"].members.erase("initial_page");
    in.members["device"].members["select_accepts"] = accepts(1, 10);
    reject(in);
    in = capture(); in.members["refresh_words_returned"] = number(5); reject(in);
    in = capture(); in.members["edits"].members.erase(edits[0]); reject(in);
    in = capture(); in.members["edits"].members[edits[2]] = number(1); reject(in);
    in = capture(); in.members["prior_labels"].members.erase(labels[2]); reject(in);
    in = capture(); in.members["unknown"] = number(0); reject(in);
    in = capture();
    const Edits wrong{{"lineEdit_19", "1"}};
    reject(in, &wrong);
    reject(in, nullptr, "w890");
    reject(in, nullptr, "w790", "faon-ehv-ocp-apply");
}

// Compare the simulated observable transfers, notice, actual device pages and Qt labels
// directly with each original execution passed by check-r5-w790-combined.py.
void compareOriginal(const Json &record) {
    const auto &stimulus = record.at("input");
    auto in = capture();
    auto &dev = in.members["device"].members;
    dev["initial_page"] = stimulus.at("initial_page");
    const unsigned refused = capture_json::uint(stimulus.at("rejected_writes"), 31);
    dev["write_accepts"] = accepts(refused, 5);
    dev["select_accepts"] = accepts(capture_json::uint(stimulus.at("rejected_selects"), 1023), 10);
    for (unsigned p = 0; p < 2; ++p)
        dev["f2_by_page"].items[p] = block(64 * p, capture_json::uint(stimulus.at("f2_lengths").items.at(p), 255));
    for (unsigned i = 0; i < 4; ++i) in.members["edits"].members[edits[i]] = stimulus.at("edits").items.at(i);
    if (stimulus.at("stop_before_read").text != "-1") in.members["refresh_words_returned"] = stimulus.at("stop_before_read");
    const auto result = run(in);
    for (unsigned p = 0; p < 2; ++p) {
        const std::string pageControl = "simulated_page_" + std::to_string(p);
        const auto &field = get(result, pageControl);
        const auto l = capture_json::uint(record.at("loadline_words").items.at(p), 65535);
        const auto o = capture_json::uint(record.at("ocp_words").items.at(p), 65535);
        expect(field.raw == "0x28=0x" + hex(l, 4) + " 0x46=0x" + hex(o, 4) +
                            " 0xf2=" + record.at("device_f2_hex").items.at(p).text, "Native page contents differ");
        const bool selected = p == capture_json::uint(record.at("final_page"), 1);
        expect(field.display == (selected ? "Selected" : "Stored"), "Native final page differs");
    }
    for (unsigned i = 0; i < 4; ++i)
        expect(get(result, labels[i]).display == record.at("label_44_to_47").items.at(i).text, "Native labels differ");

    std::array<std::string, 10> selections;
    unsigned site = 0, reads = 0;
    std::array<std::string, 4> words;
    std::size_t eventField = 0;
    for (const auto &event : record.at("trace").items) {
        const auto &e = event.items;
        const auto &tag = e.at(0).text;
        if (tag == "select") {
            site = capture_json::uint(e.at(1), 9);
            selections[site] = "select[" + e.at(2).text + (e.at(3).text == "true" ? "] " : " rejected] ");
        } else if (tag == "read_f2" || tag == "write_f2") {
            const auto &f = result.fields.at(eventField++);
            const unsigned p = capture_json::uint(e.at(1), 1);
            std::string bytes;
            for (const auto &byte : dev.at("f2_by_page").items.at(p).items) bytes += hex(capture_json::uint(byte, 255), 2);
            const bool write = tag == "write_f2";
            if (write) bytes = e.at(3).text;
            const auto raw = selections[site] + "0xbc/page" + std::to_string(p) + "[0xf2] count=" + e.at(2).text +
                             " bytes=" + std::to_string(bytes.size() / 2) + " data=" + bytes;
            expect(f.raw == raw && f.label == (write ? "FAON LL F2 write" : "FAON LL F2 read"), "Native F2 transfer differs");
            if (write) expect(f.display == ((refused & 1) ? "Rejected by simulation" : "Accepted by simulation"),
                              "Native F2 acceptance differs");
        } else if (tag == "write_word" || tag == "write_ocp") {
            const bool ll = tag == "write_word";
            const unsigned channel = ll ? site / 2 : site - 2;
            const auto start = ll ? selections[site - 1] + selections[site] : selections[site];
            const auto raw = start + "0xbc/page" + e.at(1).text + (ll ? "[0x28]=0x" : "[0x46]=0x") +
                             hex(capture_json::uint(e.at(2), 65535), 4);
            const auto &f = result.fields.at(eventField++);
            expect(f.raw == raw && f.control == edits[channel], "Native word write order or page differs");
            expect(f.display == ((refused & (2u << channel)) ? "Rejected by simulation" : "Accepted by simulation"),
                   "Native write acceptance differs");
        } else if (tag == "information") {
            const auto &f = result.fields.at(eventField++);
            expect(f.control == "pushButton_2" && f.display == e.at(2).text, "Native notice position differs");
        } else if (tag == "read_word" || tag == "read_ocp") {
            words.at(reads++) = selections[site] + "0xbc/page" + e.at(1).text +
                                (tag == "read_word" ? "[0x28]=0x" : "[0x46]=0x") +
                                hex(capture_json::uint(e.at(2), 65535), 4);
        } else if (tag == "waiting") {
            for (unsigned i = 0; i < reads; ++i) {
                const auto &f = result.fields.at(eventField++);
                expect(f.control == "refresh_read" && f.raw == words[i], "Native buffered read differs");
            }
            const auto &f = result.fields.at(eventField++);
            expect(f.control == "refresh_wait" && f.raw == selections[site] + "0xbc/page" + e.at(2).text +
                   (reads < 2 ? "[0x28]" : "[0x46]"), "Native pending transfer differs");
        } else if (tag == "publish") {
            const unsigned i = capture_json::uint(e.at(1), 3);
            const auto &f = result.fields.at(eventField++);
            expect(f.control == labels[i] && f.display == e.at(2).text && f.raw == words[i],
                   "Native QLabel publication order or source differs");
        } else if (tag == "range_error") {
            const auto &f = result.fields.at(eventField++);
            expect(f.control == "f2_range_error" && f.display == "Index " + e.at(1).text &&
                   !find(result, "pushButton_2"), "Native F2 exception differs");
        }
    }
    if (reads < 4) {
        for (unsigned i = 0; i < 4; ++i) {
            const auto &f = result.fields.at(eventField++);
            expect(f.control == labels[i] && f.raw == "Prior display retained", "Early exit published a fresh label");
        }
    }
    expect(eventField + 2 == result.fields.size(), "Unexpected simulated transfer");
}

Json eightInputs() {
    auto in = parse(R"({
        "source_build":"linux-1506",
        "edits":{"lineEdit_12":"4","lineEdit_13":"6","lineEdit_14":"127","lineEdit_15":"490",
                 "lineEdit_20":"7","lineEdit_21":"2","lineEdit_22":"701","lineEdit_23":"802"},
        "prior_labels":{},
        "device_be":{"address":190,"initial_page":1,"loadline_words":[51307,51280],"ocp_words":[4660,62550]},
        "device_bc":{"address":188,"initial_page":1,"loadline_words":[51610,51260],"ocp_words":[51081,55996]}
    })");
    for (unsigned id : {24u,25u,26u,27u,44u,45u,46u,47u})
        in.members["prior_labels"].members["label_" + std::to_string(id)] = parse("\"old-" + std::to_string(id) + "\"");
    for (const auto &key : {"device_be", "device_bc"}) {
        auto &device = in.members[key].members;
        const unsigned address = capture_json::uint(device["address"], 255);
        Json pages;
        pages.kind = Json::Array;
        pages.items = {block(address, 20), block(address + 61, 20)};
        device["f2_by_page"] = pages;
    }
    return in;
}

BoardPanelResult runEight(const Json &in, const Edits *overrideEdits = nullptr) {
    BoardPanelResult result;
    result.board = "w790";
    result.action = "vrm-second-apply";
    decodeW790SecondApply(in, result, overrideEdits);
    expect(result.panelTextEdits.size() == 8 && result.panelTextEdits.front().control == "lineEdit_12" &&
           result.panelTextEdits.back().control == "lineEdit_23", "Eight editor bindings incomplete");
    return result;
}

void eightLabels(const BoardPanelResult &r, bool preserved) {
    const unsigned ids[] = {24,25,26,27,44,45,46,47};
    const std::array<unsigned, 8> nominal{{7,6,127,490,2,8,701,802}};
    for (unsigned i = 0; i < nominal.size(); ++i) {
        const std::string label = "label_" + std::to_string(ids[i]);
        const auto &f = get(r, label);
        expect(f.display == (preserved ? "old-" + std::to_string(ids[i]) : std::to_string(nominal[i])),
               "Eight-edit labels disagree with the original slot");
    }
}

unsigned eightCases() {
    unsigned tested = 0;
    for (const char *build : {"linux-1506", "windows-1506"}) {
        auto in = eightInputs();
        in.members["source_build"].text = build;
        for (unsigned n = 0; n <= 8; ++n) {
            in.members["refresh_words_returned"] = number(n);
            const auto r = runEight(in);
            expect(get(r, "pushButton_2").display == "Applied!", "Incomplete read lost earlier Apply notice");
            eightLabels(r, n < 8);
            const char *const readOrder[] = {"VCore LL", "FIVRA LL", "FAON LL", "EHV LL",
                                             "VCore OCP", "FIVRA OCP", "FAON OCP", "EHV OCP"};
            unsigned reads = 0;
            for (const auto &f : r.fields) if (f.control == "refresh_read") {
                expect(reads < n && f.label == std::string(readOrder[reads]) + " read", "Wrong interleaved VRM read");
                ++reads;
            }
            if (n < 8) expect(reads == n && get(r, "refresh_wait").label == std::string(readOrder[n]) + " read",
                              "Wrong interrupted VRM read");
            ++tested;
        }
        for (const char *key : {"device_be", "device_bc"}) for (unsigned n : {0u, 13u, 14u, 21u}) {
            auto shortBlock = in;
            shortBlock.members[key].members["f2_by_page"].items[0] = block(13, n);
            const auto r = runEight(shortBlock);
            eightLabels(r, n < 14);
            if (n < 14) {
                expect(!find(r, "pushButton_2") && !find(r, "refresh_wait"), "F2 exception reached a later stage");
                expect(get(r, "f2_range_error").display == "Index " + std::to_string(std::max(n, 10u)),
                       "Incorrect eight-edit short-block boundary");
                const bool beFinished = std::string(key) == "device_bc";
                expect((find(r, "lineEdit_15") != nullptr) == beFinished, "Earlier 0xbe writes lost or invented");
                expect(get(r, "simulated_be_page_1").raw.find(beFinished ? "0x46=0x01ea" : "0x46=0xf456") != std::string::npos,
                       "Wrong 0xbe memory after short F2");
            }
            ++tested;
        }
        auto &be = in.members["device_be"].members;
        be["read_ports"] = parse(R"([{"switch_after":"low","alternate_bank":7,"alternate_word":43896},null])");
        in.members["edits"].members["lineEdit_14"].text.clear();
        const bool windows = std::string(build) == "windows-1506";
        expect(get(runEight(in), "label_26").display == (windows ? "2868" : "564"), "Wrong original EC bank payload");
        ++tested;
        be["read_ports"].items[0].members["missing_high_bank"] = number(7);
        const auto r = runEight(in);
        expect((find(r, "refresh_wait") != nullptr) == windows, "Lost build-specific EC cutoff");
        if (windows) eightLabels(r, true);
        ++tested;
    }
    const Edits overrideEdits{{"lineEdit_12",""}, {"lineEdit_23","1234"}};
    const auto r = runEight(eightInputs(), &overrideEdits);
    expect(!find(r, "lineEdit_12") && get(r, "label_47").display == "1234" &&
           r.panelTextEdits.front().value.empty() && r.panelTextEdits.back().value == "1234", "Eight GUI edits not retained");
    return tested + 1;
}

void eightFixtures(char **paths) {
    for (unsigned i = 0; i < 3; ++i) {
        std::ifstream file(paths[i], std::ios::binary);
        expect(file.good(), "Cannot read eight-edit fixture");
        const std::string json((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        const auto r = decodeBoardPanelCapture(json);
        expect(!r.error && r.panel == "w790_mb" && r.panelTextEdits.size() == 8, "Public eight-edit fixture route failed");
        eightLabels(r, i != 0);
        expect((find(r, "pushButton_2") != nullptr) == (i != 1), "Public fixture notice disagrees");
        if (i == 0) {
            const auto edited = simulateBoardPanelEdit(json, {{"lineEdit_23","1234"}});
            expect(!edited.error && get(edited, "label_47").display == "1234", "Public eight-field text override failed");
        }
    }
}

unsigned eightInvalidCases() {
    const auto original = eightInputs();
    const Edits unknown{{"lineEdit_99", "7"}};
    unsigned rejected = 0;
    for (unsigned i = 0; i < 8; ++i) {
        auto in = original;
        switch (i) {
        case 0: in.members.erase("device_be"); break;
        case 1: std::swap(in.members["device_be"], in.members["device_bc"]); break;
        case 2: in.members["device_be"].members["write_accepts"] = accepts(0, 5); break;
        case 3: in.members["device_bc"].members["read_ports"] = parse("[null,null]"); break;
        case 4: in.members["source_build"].text = "unknown"; break;
        case 5: in.members["refresh_words_returned"] = number(9); break;
        case 6: in.members["edits"].members.erase("lineEdit_12"); break;
        default: break;
        }
        try { runEight(in, i == 7 ? &unknown : nullptr); }
        catch (const std::invalid_argument &) { ++rejected; continue; }
        throw std::runtime_error("Malformed eight-edit capture accepted");
    }
    return rejected;
}
}

int main(int argc, char **argv) {
    if (argc >= 2 && std::string(argv[1]) == "--eight") {
        expect(argc == 2 || argc == 5, "Expected three optional complete button fixtures");
        const auto checked = eightCases();
        if (argc == 5) eightFixtures(argv + 2);
        std::cout << checked << " eight-edit simulated cases, " << eightInvalidCases() << " invalid captures rejected, "
                  << (argc == 5 ? 3 : 0) << " public fixtures passed\n";
        return 0;
    }
    simulatedCases();
    invalidCases();
    std::cout << valid << " simulated combined Apply captures passed, " << invalid << " invalid captures rejected\n";
    expect(argc <= 2, "Expected optional original execution JSONL");
    if (argc == 1) std::cout << eightCases() << " eight-edit simulated cases, " << eightInvalidCases()
                             << " invalid captures rejected\n";
    if (argc == 2) {
        std::ifstream input(argv[1]);
        expect(input.good(), "Cannot read original execution records");
        std::string line;
        unsigned paired = 0;
        while (std::getline(input, line)) {
            compareOriginal(parse(line));
            ++paired;
        }
        expect(paired != 0 && input.eof(), "Incomplete original execution stream");
        std::cout << paired << " original traces matched the combined Apply simulator\n";
    }
}
