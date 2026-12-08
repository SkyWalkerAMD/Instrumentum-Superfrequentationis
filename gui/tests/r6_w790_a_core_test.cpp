// SPDX-License-Identifier: GPL-2.0-only
#include "r6_w790_a.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>

using namespace octool::core;
namespace {
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
unsigned simulated = 0, invalid = 0;

void expect(bool ok, const std::string &detail) {
    if (!ok) throw std::runtime_error(detail);
}
Json parse(const std::string &text) { return capture_json::Parser(text).parse(); }
Json number(int value) { return parse(std::to_string(value)); }

Json fixture(const std::string &name) {
    const std::string source = __FILE__;
    const auto directory = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream in(directory + "../../analysis/fixtures/r6-w790-vrm-loadline-" + name + ".json", std::ios::binary);
    expect(in.good(), "Missing W790 dialog fixture " + name);
    return parse(std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()));
}

BoardPanelResult decode(const Json &capture, const Edits *edits = nullptr) {
    BoardPanelResult out;
    out.board = capture.at("board").text;
    out.action = capture.at("action").text;
    decodeR6W790A(capture.at("inputs"), out, edits);
    ++simulated;
    return out;
}

const BoardPanelField &field(const BoardPanelResult &out, const std::string &control) {
    for (const auto &f : out.fields) if (f.control == control) return f;
    throw std::runtime_error("Missing W790 dialog field " + control);
}

std::vector<unsigned> registers(const BoardPanelResult &out, unsigned row) {
    std::istringstream buffer(field(out, "device_row_" + std::to_string(row)).raw);
    std::string item;
    std::vector<unsigned> words;
    while (std::getline(buffer, item, ',')) words.push_back(static_cast<unsigned>(std::stoul(item)));
    expect(words.size() == 6, "Expected six register words");
    return words;
}

void rejects(const Json &in, const Edits *edits = nullptr) {
    try { decode(in, edits); }
    catch (const std::invalid_argument &) { ++invalid; return; }
    throw std::runtime_error("Accepted an invalid W790 capture or control");
}

void fixtureCases() {
    expect(w790VrmChoiceText(0, 1) == "75%" && w790VrmChoiceText(1, 1) == "50%" &&
           w790VrmChoiceText(2, 15) == "40mV/uS" && w790VrmChoiceText(3, 0) == "Same as Up" &&
           w790VrmChoiceText(3, 15) == "3.75 of Up" && w790VrmChoiceText(3, -1).empty() &&
           w790VrmChoiceText(3, 16).empty() && w790VrmChoiceText(4, 0).empty(), "Original VRM combo options");
    auto in = fixture("apply");
    const auto got = decode(in);
    expect(got.panel == "w790_vrm_module" && got.panelTextEdits.size() == 7, "Wrong window or editing model");
    expect(got.panelTextEdits[0].maximumIndex == -1 && got.panelTextEdits[3].maximumIndex == 3 &&
           got.panelTextEdits[4].maximumIndex == 1 && got.panelTextEdits[6].maximumIndex == 15, "Wrong combo limits");
    expect(registers(got, 1) == std::vector<unsigned>({25,230,65485,2,1,115}), "Wrong VMin/VMax or negative LL");
    expect(field(got, "lineEdit_6").display == "19.98" && field(got, "lineEdit_9").display == "19.98" &&
           field(got, "lineEdit_3").display == "0.332031" && field(got, "lineEdit_12").display == "0.332031",
           "Wrong source for BC rows");
    expect(field(got, "pushButton_2").display == "Applied!" && field(got, "vrm_gate").raw == "2", "Notice or gate");
    const Edits overrides{{"lineEdit_6","1.25"},{"comboBox_5","-1"},{"comboBox_8","15"}};
    const auto edited = decode(in, &overrides);
    expect(field(edited, "lineEdit_9").display == "1.25" && registers(edited, 1)[2] == 64 &&
           field(edited, "comboBox_5").raw == "65535" && field(edited, "comboBox_5").display.empty() &&
           field(edited, "comboBox_8").raw == "15", "Edit override or invalid index");
    const auto shortRead = decode(fixture("short"));
    expect(shortRead.panelTextEdits.empty() && field(shortRead, "vrm_gate").raw == "0" &&
           field(shortRead, "lineEdit_3").display == "0.332031" && field(shortRead, "lineEdit_12").display == "old-lineEdit_12",
           "Failed BC read overwrote a row");
    auto afterNotice = in;
    afterNotice.members["inputs"].members["transfers"] = fixture("short").at("inputs").at("transfers");
    const auto interrupted = decode(afterNotice);
    expect(field(interrupted, "pushButton_2").display == "Applied!" && registers(interrupted, 1)[2] == 65485 &&
           field(interrupted, "lineEdit_6").display == "19.98" && field(interrupted, "lineEdit_9").display == "old-lineEdit_9",
           "Completed FIVRA write and first two setters must precede the BC exception");
    in.members["inputs"].members["devices"].items[0].members["pages"].items[0].items[4] = number(164);
    const auto distinct = decode(in);
    expect(field(distinct, "comboBox_3").raw == "4" && field(distinct, "comboBox_4").raw == "10" &&
           field(distinct, "comboBox_15").raw == "4", "Page-zero DVID and BC alias");
}

void masksAndNumericEdits() {
    const struct { const char *input; int word; } edits[] = {
        {"", -1}, {"bad",0}, {" ",0}, {"-0",0}, {"-1",65485}, {"-0.01953125",65535},
        {"+1.25",64}, {"0.01953124",0}, {"0.01953125",1}, {"19.9609375",1022},
        {"19.98",1022}, {"19.980001",1022}, {"100",1022}, {"-1e100",0}, {"nan",0}, {"inf",1022},
        {"1,25",0}, {"\xc2\xa0" "2.5",128}
    };
    const std::array<unsigned, 4> initial{{17,81,178,529}};
    for (unsigned r = 0; r < 4; ++r) {
        auto capture = fixture("apply");
        auto &in = capture.members["inputs"];
        in.members["row"] = number(static_cast<int>(r));
        auto &row = in.members["rows"].items[r].items;
        row[0].text.clear();
        row[1].text.clear();
        for (const auto &edit : edits) {
            row[2].text = edit.input;
            const auto out = decode(capture);
            expect(registers(out,r)[2] == (edit.word < 0 ? initial[r] : static_cast<unsigned>(edit.word)),
                   "W790 conversion " + std::string(edit.input));
        }
        row[2].text = "7.5";
        for (unsigned mask = 0; mask < 4; ++mask) {
            auto tr = parse("{}");
            if (mask & 1u) tr.members["reject_select"] = parse("[0]");
            if (mask & 2u) tr.members["reject_block"] = parse("[0]");
            in.members["transfers"] = tr;
            const auto out = decode(capture);
            const unsigned dest = mask & 1u ? (r < 2 ? 1u : 2u) : r;
            for (unsigned slot = 0; slot < 4; ++slot)
                expect(registers(out,slot)[2] == (slot == dest && !(mask & 2u) ? 384u : initial[slot]),
                       "Independent device/page refusal");
        }
    }
}

void refreshBoundaries() {
    auto capture = fixture("short");
    auto &in = capture.members["inputs"];
    for (unsigned index = 0; index < 16; ++index) {
        for (unsigned length = 0; length <= 6; ++length) {
            // This exact refresh and its Apply counterpart are checked with the shipped fixtures above.
            if (index == 8 && length == 2) continue;
            in.members["transfers"] = parse("{\"reply_length\":{\"index\":" + std::to_string(index) +
                                            ",\"length\":" + std::to_string(length) + "}}");
            const auto out = decode(capture);
            expect(field(out,"vrm_refresh_state").raw == (length < 4 ? "short-block" : "returned"), "Block vector boundary");
            expect(field(out,"vrm_reply_count").raw == std::to_string(length < 4 ? index + 1 : 16), "Exact reply prefix");
            expect(field(out,"lineEdit_3").display == (length >= 4 || index >= 8 ? "0.332031" : "old-lineEdit_3"),
                   "First two rows must be published together");
            expect(field(out,"lineEdit_12").display == (length >= 4 ? "0.332031" : "old-lineEdit_12"),
                   "Second two rows must be published together");
        }
    }
    for (unsigned index = 0; index < 8; ++index) {
        in.members["transfers"] = parse("{\"missing_word\":" + std::to_string(index) + "}");
        const auto out = decode(capture);
        expect(field(out,"vrm_refresh_state").raw == "waiting-word" && field(out,"vrm_gate").raw == "0" &&
               field(out,"vrm_reply_count").raw == std::to_string((index / 2) * 4), "Word wait is a separate boundary");
    }
    auto &be = in.members["devices"].items[0].members;
    be["selector"] = number(12);
    be["retained_replies"] = parse("[73,802]");
    in.members["transfers"] = parse("{\"reject_block\":[0]}");
    expect(field(decode(capture), "lineEdit_3").display == "1.42578", "Refused CD reselect must use retained selector");
}

void invalidInputs() {
    const auto apply = fixture("apply");
    auto bad = apply;
    bad.members["board"].text = "w890";
    rejects(bad);
    bad = apply;
    bad.members["action"].text = "vrm-second-apply";
    rejects(bad);
    for (const auto &pair : std::vector<std::pair<std::string,std::string>>{
        {"row", "4"}, {"rows", "[]"}, {"devices", "[]"}, {"source_build", "\"other\""}, {"unexpected", "0"},
        {"transfers", "{\"reject_block\":[20]}"}, {"transfers", "{\"reject_select\":[0,0]}"},
        {"transfers", "{\"reject_word\":[2]}"}, {"transfers", "{\"missing_word\":8}"},
        {"transfers", "{\"reply_length\":{\"index\":0,\"length\":-1}}"}, {"transfers", "{\"offset\":0}"}}) {
        bad = apply;
        bad.members["inputs"].members[pair.first] = parse(pair.second);
        rejects(bad);
    }
    for (const auto &pair : std::vector<std::pair<std::string,std::string>>{
        {"address","190"}, {"selected_page","2"}, {"selector","0"}, {"exponent","-2147483649"},
        {"pages","[[0]]"}, {"retained_replies","[3]"}}) {
        bad = apply;
        bad.members["inputs"].members["devices"].items[1].members[pair.first] = parse(pair.second);
        rejects(bad);
    }
    for (const Edits &edits : {Edits{{"comboBox","0"}}, Edits{{"comboBox_6","2"}}, Edits{{"lineEdit_3","1"}},
                               Edits{{"comboBox_5","-2"}}, Edits{{"comboBox_8","1.5"}}}) rejects(apply, &edits);
    const Edits empty;
    rejects(fixture("short"), &empty);
}

std::string hexText(const std::string &text) {
    static const char digits[] = "0123456789abcdef";
    std::string hex;
    for (const char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        hex += digits[byte >> 4];
        hex += digits[byte & 15u];
    }
    return hex;
}
}

int main(int argc, char **argv) {
    if (argc == 2 && std::string(argv[1]) == "--batch") {
        std::string line;
        while (std::getline(std::cin, line)) {
            const auto result = decode(parse(line));
            for (const auto &f : result.fields) std::cout << f.control << '\t' << hexText(f.raw) << '\t' << hexText(f.display) << '\n';
            std::cout << '\n';
        }
        return 0;
    }
    expect(argc == 1, "Unexpected W790 test arguments");
    fixtureCases();
    masksAndNumericEdits();
    refreshBoundaries();
    invalidInputs();
    std::cout << simulated << " successful W790 VRM captures and " << invalid << " expected rejections\n";
}
