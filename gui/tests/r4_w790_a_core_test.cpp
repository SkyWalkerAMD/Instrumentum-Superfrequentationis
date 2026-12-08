// SPDX-License-Identifier: GPL-2.0-only
#include "r4_w790_a.h"
#include "bounded_json.h"

#include <iostream>
#include <stdexcept>

using namespace octool::core;

namespace {
using Edits = std::map<std::string, std::string>;
const char refresh[] = "faon-ehv-ocp-refresh";
const char apply[] = "faon-ehv-ocp-apply";
unsigned cases = 0;

void expect(bool value, const char *message) {
    if (!value) throw std::runtime_error(message);
}

struct Shot {
    BoardPanelResult result;
    Edits edits;
};

Shot decode(const char *action, const std::string &inputs, const Edits *overrides = nullptr,
            const char *board = "w790") {
    Shot shot;
    shot.result.board = board;
    shot.result.action = action;
    const auto parsed = capture_json::Parser(inputs, BoardPanelCaptureMaxBytes).parse();
    shot.edits = decodeW790OcpAction(action, parsed, shot.result, overrides);
    return shot;
}

std::string device(const std::string &extra = "", const std::string &words = "[61731,54321]",
                   unsigned address = 188, unsigned command = 70) {
    return R"("device":{"address":)" + std::to_string(address) + R"(,"command":)" + std::to_string(command) +
           R"(,"page_words":)" + words + extra + "}";
}

std::string inputs(const std::string &faon, const std::string &ehv, const std::string &extra = "",
                   const std::string &words = "[61731,54321]") {
    // faon and ehv contain JSON-escaped text.
    return "{" + device(extra, words) + R"(,"edits":{"lineEdit_22":")" + faon + R"(","lineEdit_23":")" + ehv + "\"}}";
}

void field(const BoardPanelField &f, const char *control, const char *caption,
           const std::string &raw, const std::string &display) {
    expect(f.control == control && f.label == caption && f.visible, "Wrong OCP control binding");
    expect(f.raw == raw && f.display == display, "Wrong OCP raw word or display");
}

void pageSelects() {
    struct Expected { const char *pages; unsigned faon, ehv; };
    // Original instruction outcomes from r4-w790-adversarial.json, ordered by
    // initial active page then selector-acceptance mask (two writes, two reads).
    const Expected expected[2][16] = {
        {{"0011",1110,1110}, {"0011",1110,1110}, {"0111",456,456}, {"0111",456,456},
         {"0000",456,456}, {"0000",456,456}, {"0100",123,123}, {"0100",123,123},
         {"0011",1110,1110}, {"0011",1110,1110}, {"0111",456,456}, {"0111",456,456},
         {"0001",456,1110}, {"0001",456,1110}, {"0101",123,456}, {"0101",123,456}},
        {{"1111",456,456}, {"0011",1110,1110}, {"1111",456,456}, {"0111",456,456},
         {"1100",291,291}, {"0000",456,456}, {"1100",291,291}, {"0100",123,123},
         {"1111",456,456}, {"0011",1110,1110}, {"1111",456,456}, {"0111",456,456},
         {"1101",291,456}, {"0001",456,1110}, {"1101",291,456}, {"0101",123,456}}
    };
    for (unsigned initial = 0; initial <= 1; ++initial) {
        for (unsigned mask = 0; mask < 16; ++mask) {
            const auto accepted = [mask](unsigned bit) { return (mask & (1u << bit)) ? "true" : "false"; };
            const std::string options = R"(,"initial_page":)" + std::to_string(initial) +
                R"(,"write_page_select_accepts":[)" + accepted(0) + "," + accepted(1) +
                R"(],"read_page_select_accepts":[)" + accepted(2) + "," + accepted(3) + "]";
            const auto shot = decode(apply, inputs("123", "456", options, "[41251,62550]"));
            const auto &f = shot.result.fields;
            const auto &oracle = expected[initial][mask];
            expect(f.size() == 5 && f[2].display == "Applied!", "Incomplete W790 OCP selector replay");
            const unsigned slots[] = {0,1,3,4};
            for (unsigned i = 0; i < 4; ++i) {
                const auto &raw = f[slots[i]].raw;
                const auto source = std::string("0xbc/page") + oracle.pages[i] + "[0x46]";
                expect(raw.find(source) != std::string::npos, "OCP word used a different physical page");
                expect((raw.find(" rejected]") != std::string::npos) == !(mask & (1u << i)),
                       "OCP page-selection outcome missing from the transfer");
            }
            expect(f[3].display == std::to_string(oracle.faon) && f[4].display == std::to_string(oracle.ehv),
                   "OCP labels differ from original rejected-selector replay");
            ++cases;
        }
    }
    const auto skipped = decode(apply, inputs("", "456",
        R"(,"initial_page":0,"write_page_select_accepts":[false,false],"accepts_ehv_word":false)"));
    field(skipped.result.fields[0], "lineEdit_23", "EHV OCP write", "select[1 rejected] 0xbc/page0[0x46]=0x01c8",
          "Rejected by simulation");
    expect(skipped.result.fields[2].display == "291" && skipped.result.fields[3].display == "1073",
           "Discarded word changed the previously selected page");
    ++cases;
    const auto refreshOnly = decode(refresh, "{" + device(R"(,"read_page_select_accepts":[false,false])") + "}");
    expect(refreshOnly.result.fields[0].display == "1073" && refreshOnly.result.fields[1].display == "1073",
           "Refresh lost the page selected by the preceding load-line reads");
    ++cases;
}

void refreshAndApply() {
    const auto r = decode(refresh, "{" + device("", "[65535,4096]") + "}");
    expect(r.result.panel == "w790_mb" && r.result.fields.size() == 2 && r.edits.empty(), "Wrong OCP refresh");
    field(r.result.fields[0], "label_46", "FAON OCP", "0xbc/page0[0x46]=0xffff", "4095");
    field(r.result.fields[1], "label_47", "EHV OCP", "0xbc/page1[0x46]=0x1000", "0");
    ++cases;

    const auto empty = decode(apply, inputs("", ""));
    expect(empty.result.fields.size() == 3, "Empty OCP edits issued a write");
    field(empty.result.fields[0], "pushButton_2", "Write", "", "Applied!");
    field(empty.result.fields[1], "label_46", "FAON OCP", "0xbc/page0[0x46]=0xf123", "291");
    field(empty.result.fields[2], "label_47", "EHV OCP", "0xbc/page1[0x46]=0xd431", "1073");
    ++cases;

    const Edits overrides{{"lineEdit_22", ""}, {"lineEdit_23", "  +17  "}};
    const auto overridden = decode(apply, inputs("999", "5"), &overrides);
    expect(overridden.edits == overrides && overridden.result.fields.size() == 4, "Incorrect OCP override");
    field(overridden.result.fields[0], "lineEdit_23", "EHV OCP write", "select[1] 0xbc/page1[0x46]=0x0011",
          "Accepted by simulation");
    field(overridden.result.fields[2], "label_46", "FAON OCP", "0xbc/page0[0x46]=0xf123", "291");
    field(overridden.result.fields[3], "label_47", "EHV OCP", "0xbc/page1[0x46]=0x0011", "17");
    ++cases;

    for (unsigned accept = 0; accept < 4; ++accept) {
        const bool faon = (accept & 1) != 0, ehv = (accept & 2) != 0;
        const std::string outcomes = std::string(R"(,"accepts_faon_word":)") + (faon ? "true" : "false") +
                                     R"(,"accepts_ehv_word":)" + (ehv ? "true" : "false");
        const auto both = decode(apply, inputs("3072", "7", outcomes));
        const auto &f = both.result.fields;
        expect(f.size() == 5 && both.edits.at("lineEdit_22") == "3072", "Missing OCP writes or retained edit");
        field(f[0], "lineEdit_22", "FAON OCP write", "select[0] 0xbc/page0[0x46]=0x0bff",
              faon ? "Accepted by simulation" : "Rejected by simulation");
        field(f[1], "lineEdit_23", "EHV OCP write", "select[1] 0xbc/page1[0x46]=0x0007",
              ehv ? "Accepted by simulation" : "Rejected by simulation");
        field(f[2], "pushButton_2", "Write", "", "Applied!");
        field(f[3], "label_46", "FAON OCP", faon ? "0xbc/page0[0x46]=0x0bff" : "0xbc/page0[0x46]=0xf123",
              faon ? "3071" : "291");
        field(f[4], "label_47", "EHV OCP", ehv ? "0xbc/page1[0x46]=0x0007" : "0xbc/page1[0x46]=0xd431",
              ehv ? "7" : "1073");
        ++cases;
    }
}

void qtInputs() {
    struct Input { const char *text; unsigned word; };
    const Input values[] = {
        {"0", 0}, {"3070", 3070}, {"3071", 3071}, {"3072", 3071}, {"4294967295", 3071},
        {"4294967296", 0}, {"0004294967296", 0}, {"-15", 0}, {"0x1", 0}, {"1.0", 0}, {"1,234", 0},
        {"garbage", 0}, {" ", 0}, {"1\\u00002", 0}, {"\\u0667", 0}, {"\\u00a0+0018\\u3000", 18}
    };
    for (const auto &value : values) {
        const auto shot = decode(apply, inputs(value.text, ""));
        expect(shot.result.fields.size() == 4 && shot.result.fields[2].display == std::to_string(value.word),
               "Wrong QString conversion or OCP cap");
        ++cases;
    }
}

std::string status(unsigned busy, const char *tail) {
    std::string result = "[";
    for (unsigned i = 0; i < busy; ++i) result += i == 0 ? "0" : ",0";
    if (busy && *tail) result += ',';
    return result + tail + "]";
}

std::string readbacks(const std::string &polls, const std::string &bytes = "[188,250]") {
    return R"(,"readbacks":[{"status_reads":)" + polls + R"(,"data_bytes":)" + bytes + "},null]";
}

void polling() {
    struct Reply { unsigned busy; const char *tail; const char *detail; };
    const Reply replies[] = {
        {0, "255", "1 EC status poll(s), 0 resubmission(s), ready."},
        {49, "128", "50 EC status poll(s), 0 resubmission(s), ready."},
        {50, "128,128", "52 EC status poll(s), 1 resubmission(s), ready."},
        {51, "128", "52 EC status poll(s), 0 resubmission(s), ready."},
        {52, "", "52 EC status poll(s), 0 resubmission(s), still busy at data read."}
    };
    for (const auto &reply : replies) {
        const auto shot = decode(apply, inputs("3", "4", readbacks(status(reply.busy, reply.tail))));
        expect(shot.result.detail.find(reply.detail) != std::string::npos, "Wrong EC ready / timeout / retry branch");
        field(shot.result.fields[3], "label_46", "FAON OCP", "0xbc/page0[0x46]=0xfabc", "2748");
        field(shot.result.fields[4], "label_47", "EHV OCP", "0xbc/page1[0x46]=0x0004", "4");
        ++cases;
    }
    const auto retry = decode(apply, inputs("", "99",
        R"(,"write_status_reads":[null,)" + status(50, "128,128") + "]"));
    expect(retry.result.detail == "EHV OCP write used 52 EC status poll(s), 1 resubmission(s), ready.",
           "Write did not resubmit on poll 51");
    field(retry.result.fields.back(), "label_47", "EHV OCP", "0xbc/page1[0x46]=0x0063", "99");
    ++cases;
    for (bool accept : {true, false}) {
        const auto shot = decode(apply, inputs("18", "", R"(,"write_status_reads":[)" + status(52, "") +
            R"(,null],"accepts_faon_word":)" + (accept ? "true" : "false")));
        expect(shot.result.detail == "FAON OCP write used 52 EC status poll(s), 0 resubmission(s), still busy at return.",
               "Busy write incorrectly acquired acknowledgement");
        expect(shot.result.fields[1].display == "Applied!" && shot.result.fields[2].display == (accept ? "18" : "291"),
               "Write status incorrectly determines device acceptance");
        ++cases;
    }
}

void reject(const char *action, const std::string &text, const Edits *overrides = nullptr,
            const char *board = "w790") {
    try {
        decode(action, text, overrides, board);
    } catch (const std::invalid_argument &) {
        ++cases;
        return;
    }
    throw std::runtime_error("Unexpectedly accepted malformed or unrelated W790 OCP capture");
}

void boundaries() {
    reject(refresh, "{" + device("", "[1,2]", 190) + "}");
    reject(refresh, "{" + device("", "[1,2]", 188, 40) + "}");
    reject(refresh, "{" + device("", "[1]") + "}");
    reject(refresh, "{" + device("", "[65536,0]") + "}");
    reject("faon-ehv-loadline-apply", inputs("1", "2"));
    reject(apply, inputs("1", "2"), nullptr, "w890");
    reject(refresh, inputs("", ""));
    reject(apply, "{" + device() + "}");
    const Edits wrongEdit{{"lineEdit_21","8"}};
    reject(apply, inputs("", ""), &wrongEdit);
    reject(refresh, "{" + device() + "}", &wrongEdit);
    reject(apply, inputs("", "", R"(,"accepts_faon_word":1)"));
    reject(apply, inputs("", "", R"(,"readbacks":[null])"));
    reject(apply, inputs("", "", readbacks("[128]", "[3]")));
    reject(apply, inputs("", "", readbacks("[128]", "[3,256]")));
    reject(apply, inputs("", "", readbacks("[]")));
    reject(apply, inputs("", "", readbacks("[0]")));
    reject(apply, inputs("", "", readbacks(status(50, "128"))));
    reject(apply, inputs("", "", readbacks("[128,0]")));
    reject(apply, inputs("", "", readbacks(status(52, "128"))));
    reject(refresh, "{" + device(R"(,"write_status_reads":[null,null])") + "}");
    reject(apply, inputs("", "", R"(,"write_status_reads":[[128],null])"));
    reject(apply, inputs("1", "", R"(,"write_status_reads":[[0],null])"));
    reject(apply, inputs("1", "", R"(,"write_status_reads":[[128]])"));
    reject(apply, inputs("1", "2", R"(,"initial_page":2)"));
    reject(apply, inputs("1", "2", R"(,"write_page_select_accepts":[false,true])"));
    reject(apply, inputs("", "2", R"(,"write_page_select_accepts":[true,false])"));
    reject(refresh, "{" + device(R"(,"read_page_select_accepts":[true])") + "}");
    reject(refresh, "{" + device(R"(,"read_page_select_accepts":[0,1])") + "}");
}
}

int main() {
    refreshAndApply();
    pageSelects();
    qtInputs();
    polling();
    boundaries();
    std::cout << "W790 OCP simulated cases passed: " << cases << '\n';
}
