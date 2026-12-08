// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"

#include <cassert>
#include <iostream>
#include <string>

using namespace octool::core;

namespace {
std::string capture(const std::string &action, const std::string &inputs,
                    unsigned vendor = 0x8086, bool gnr = false) {
    return "{\"schema\":1,\"board\":\"w790\",\"pci_vendor\":" + std::to_string(vendor) +
           ",\"gnr_sp\":" + (gnr ? "true" : "false") + ",\"action\":\"" + action +
           "\",\"inputs\":" + inputs + "}";
}

void label(const BoardPanelField &field, const char *control, const char *name,
           const char *raw, const char *display) {
    assert(field.control == control && field.label == name && field.visible);
    assert(field.raw == raw && field.display == display);
}

void rejected(const std::string &text) {
    const auto result = decodeBoardPanelCapture(text);
    assert(result.error && !result.detail.empty() && result.fields.empty());
}

void railReads() {
    // Original refresh replay: positive magnitude, negative magnitude, negative zero.
    const std::string replies = R"({"reads":[{"address":34,"command":1,"value":1},{"address":34,"command":2,"value":129},{"address":34,"command":3,"value":128}]})";
    const auto snapshot = decodeBoardPanelCapture(capture("rails-refresh", replies));
    assert(!snapshot.error && snapshot.panel == "w790_mb" && snapshot.fields.size() == 3);
    label(snapshot.fields[0], "label_13", "PCH_V082", "1", "830");
    label(snapshot.fields[1], "label_14", "PCH_V105", "129", "1040");
    label(snapshot.fields[2], "label_16", "VNN Main", "128", "1020");

    const std::string extremes = R"({"reads":[{"address":34,"command":1,"value":127},{"address":34,"command":2,"value":128},{"address":34,"command":3,"value":255}]})";
    const auto limits = decodeBoardPanelCapture(capture("rails-refresh", extremes));
    assert(!limits.error && limits.fields.size() == 3);
    label(limits.fields[0], "label_13", "PCH_V082", "127", "2090");
    label(limits.fields[1], "label_14", "PCH_V105", "128", "1050");
    label(limits.fields[2], "label_16", "VNN Main", "255", "-250");

    rejected(capture("rails-refresh", replies, 0x8086, true));
    rejected(capture("rails-refresh", replies, 0x1022));
    rejected(capture("rails-refresh", replies, 0x1002));
    assert(!decodeBoardPanelCapture(capture("rails-refresh", replies, 0x1234)).error);
}

void invalidReads() {
    const std::string prefix = R"({"reads":[{"address":34,"command":1,"value":0},{"address":34,"command":2,"value":0})";
    rejected(capture("rails-refresh", prefix + "]}"));
    for (const char *last : {
            R"({"address":32,"command":3,"value":0})",
            R"({"address":34,"command":2,"value":0})",
            R"({"address":34,"command":3,"value":null})",
            R"({"address":34,"command":3,"value":256})",
            R"({"address":34,"command":3,"value":1.1})",
            R"({"address":34,"command":3,"value":0,"error":5})"}) {
        rejected(capture("rails-refresh", prefix + "," + last + "]}"));
    }
    rejected(capture("unrecognized", "{}"));
}

std::string loadlineTransaction(const std::string &word, unsigned address = 190, unsigned page = 0) {
    return R"({"op":"write-ec","register":0,"bank":4,"value":0},)"
           R"({"op":"write-byte","address":)" + std::to_string(address) + R"(,"command":0,"value":)" +
           std::to_string(page) + R"(},{"op":"read-word","address":)" + std::to_string(address) +
           R"(,"command":40,"value":)" + word +
           R"(},{"op":"write-ec","register":0,"bank":4,"value":2})";
}

std::string loadlineInputs(const std::string &vcore, const std::string &fivra) {
    return "{\"transactions\":[" + loadlineTransaction(vcore) + "," + loadlineTransaction(fivra) + "]}";
}

BoardPanelResult loadlines(unsigned vcore, unsigned fivra) {
    return decodeBoardPanelCapture(capture("loadline-refresh",
        loadlineInputs(std::to_string(vcore), std::to_string(fivra))));
}

void loadlineLevels() {
    const auto shared = loadlines(0xc880, 0xc880);
    assert(!shared.error && shared.panel == "w790_mb" && shared.fields.size() == 2);
    label(shared.fields[0], "label_24", "VCore LL", "0xbe[0x28]=0xc880", "2");
    label(shared.fields[1], "label_25", "FIVRA LL", "0xbe[0x28]=0xc880", "1");

    const auto extremes = loadlines(0xffff, 0x0000);
    assert(!extremes.error && extremes.fields.size() == 2);
    label(extremes.fields[0], "label_24", "VCore LL", "0xbe[0x28]=0xffff", "1");
    label(extremes.fields[1], "label_25", "FIVRA LL", "0xbe[0x28]=0x0000", "8");

    // Golden transition pairs from rd_ll / rd_ll2. The exact bound still takes
    // the next level, and the two reads may return different words.
    const unsigned vcore[] = {0xc88b, 0xc86b, 0xc85d, 0xc84c, 0xc83f, 0xc829, 0xc814};
    const unsigned fivra[] = {0xc87f, 0xc858, 0xc849, 0xc83a, 0xc82a, 0xc81b, 0xc80c};
    for (unsigned i = 0; i < 7; ++i) {
        const auto edge = loadlines(vcore[i], fivra[i]);
        const auto above = loadlines(vcore[i] + 1, fivra[i] + 1);
        assert(!edge.error && edge.fields.size() == 2 && !above.error && above.fields.size() == 2);
        for (unsigned field = 0; field < 2; ++field) {
            assert(edge.fields[field].display == std::to_string(i + 2));
            assert(above.fields[field].display == std::to_string(i + 1));
        }
    }
}

void invalidLoadlineReads() {
    const auto valid = loadlineInputs("51328", "51328");
    struct Change { const char *from, *to; };
    const Change changes[] = {
        {R"("bank":4)", R"("bank":0)"},
        {R"("command":0,"value":0)", R"("command":0,"value":1)"},
        {R"("address":190,"command":40)", R"("address":188,"command":40)"},
        {R"("command":40)", R"("command":41)"},
        {R"("op":"read-word")", R"("op":"read-byte")"},
        {R"("bank":4,"value":2)", R"("bank":4,"value":0)"},
        {R"("value":51328)", R"("error":5)"}
    };
    for (const auto &change : changes) {
        auto text = valid;
        const auto index = text.rfind(change.from);
        assert(index != std::string::npos);
        text.replace(index, std::string(change.from).size(), change.to);
        rejected(capture("loadline-refresh", text));
    }
    rejected(capture("loadline-refresh", loadlineInputs("null", "0")));
    rejected(capture("loadline-refresh", loadlineInputs("0", "65536")));
    rejected(capture("loadline-refresh", "{\"transactions\":[" + loadlineTransaction("51328") + "]}"));
    rejected(capture("loadline-refresh", valid, 0x8086, true));
}

std::string auxLoadlineReads(unsigned first, unsigned second, unsigned page0 = 0, unsigned page1 = 1) {
    return "{\"transactions\":[" + loadlineTransaction(std::to_string(first), 188, page0) + "," +
           loadlineTransaction(std::to_string(second), 188, page1) + "]}";
}

void faonEhvReadbacks() {
    const char *action = "faon-ehv-loadline-refresh";
    const auto read = decodeBoardPanelCapture(capture(action, auxLoadlineReads(0xc880, 0xc880)));
    assert(!read.error && read.fields.size() == 2);
    label(read.fields[0], "label_44", "FAON LL", "0xbc/page0[0x28]=0xc880", "6");
    label(read.fields[1], "label_45", "EHV LL", "0xbc/page1[0x28]=0xc880", "6");
    const unsigned bounds[] = {0xc999, 0xc972, 0xc932, 0xc8f5, 0xc8b7, 0xc87a, 0xc83c};
    for (unsigned i = 0; i < 7; ++i) {
        const auto boundary = decodeBoardPanelCapture(capture(action, auxLoadlineReads(bounds[i], bounds[i] + 1)));
        assert(!boundary.error && boundary.fields.size() == 2);
        assert(boundary.fields[0].display == std::to_string(i + 2));
        assert(boundary.fields[1].display == std::to_string(i + 1));
    }
    const auto full = decodeBoardPanelCapture(capture(action, auxLoadlineReads(65535, 0)));
    assert(!full.error && full.fields.size() == 2);
    assert(full.fields[0].display == "1" && full.fields[1].display == "8");
    rejected(capture(action, loadlineInputs("51328", "51328")));
    rejected(capture("loadline-refresh", auxLoadlineReads(0xc880, 0xc880)));
    rejected(capture(action, auxLoadlineReads(0, 0, 1, 0)));
    rejected(capture(action, auxLoadlineReads(0, 0, 0, 0)));
    rejected(capture(action, auxLoadlineReads(0, 0), 0x8086, true));
}

const std::string f2Bytes = R"(,"f2":[0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19])";

std::string auxApply(const std::string &faon, const std::string &ehv, const std::string &deviceExtra) {
    return capture("faon-ehv-loadline-apply", R"({"edits":{"lineEdit_20":")" + faon +
        R"(","lineEdit_21":")" + ehv + R"("},"device":{"address":188,"page_words":[51328,51328])" + deviceExtra + "}}");
}

void faonEhvApply() {
    // EHV's helper selects 1 and then 0. The confirmation precedes independent
    // page readbacks. No F2 data is accessed unless the FAON edit is nonempty.
    const auto read = decodeBoardPanelCapture(auxApply("", "8", ""));
    assert(!read.error && read.fields.size() == 4 && read.w790LoadlineEdits.at("lineEdit_21") == "8");
    label(read.fields[0], "lineEdit_21", "EHV LL write", "select[1,0] 0xbc/page0[0x28]=0xc800", "Accepted by simulation");
    label(read.fields[1], "pushButton_2", "Write", "", "Applied!");
    label(read.fields[2], "label_44", "FAON LL", "0xbc/page0[0x28]=0xc800", "8");
    label(read.fields[3], "label_45", "EHV LL", "0xbc/page1[0x28]=0xc880", "6");

    const auto base = auxApply("", "8", f2Bytes);
    const auto faonOnly = simulateW790LoadlineEdit(base, {{"lineEdit_20","4"}, {"lineEdit_21",""}});
    assert(!faonOnly.error && faonOnly.fields.size() == 6 && faonOnly.w790LoadlineEdits.at("lineEdit_21").empty());
    label(faonOnly.fields[0], "lineEdit_20", "FAON LL F2 block read",
          "0xbc/page0[0xf2]=000102030405060708090a0b0c0d0e0f10111213", "Read in simulation");
    label(faonOnly.fields[1], "lineEdit_20", "FAON LL F2 block write",
          "0xbc/page0[0xf2]=00010203040506070809607060aa0e0f10111213", "Accepted by simulation");
    label(faonOnly.fields[2], "lineEdit_20", "FAON LL write", "select[0,0] 0xbc/page0[0x28]=0xc8f6", "Accepted by simulation");
    assert(faonOnly.fields[3].display == "Applied!" && faonOnly.fields[4].display == "4" && faonOnly.fields[5].display == "6");

    const auto both = simulateW790LoadlineEdit(base, {{"lineEdit_20","2"}});
    assert(!both.error && both.fields.size() == 7 && both.w790LoadlineEdits.at("lineEdit_21") == "8");
    assert(both.fields[2].raw == "select[0,0] 0xbc/page0[0x28]=0xc973");
    assert(both.fields[3].raw == "select[1,0] 0xbc/page0[0x28]=0xc800");
    assert(both.fields[4].display == "Applied!" && both.fields[5].display == "8" && both.fields[6].display == "6");
    const auto cleared = simulateW790LoadlineEdit(base, {{"lineEdit_21",""}});
    assert(!cleared.error && cleared.fields.size() == 3);
    assert(cleared.fields[0].display == "Applied!" && cleared.fields[1].display == "6" && cleared.fields[2].display == "6");

    const auto denied = decodeBoardPanelCapture(auxApply("2", "8", f2Bytes +
        R"(,"accepts_faon_block":false,"accepts_faon_word":false,"accepts_ehv_word":false)"));
    assert(!denied.error && denied.fields.size() == 7);
    for (unsigned i = 1; i <= 3; ++i) assert(denied.fields[i].display == "Rejected by simulation");
    assert(denied.fields[4].display == "Applied!" && denied.fields[5].display == "6" && denied.fields[6].display == "6");
    const auto onlyFaonWord = decodeBoardPanelCapture(auxApply("2", "8", f2Bytes +
        R"(,"accepts_faon_block":false,"accepts_ehv_word":false)"));
    assert(!onlyFaonWord.error && onlyFaonWord.fields.size() == 7);
    assert(onlyFaonWord.fields[1].display == "Rejected by simulation" && onlyFaonWord.fields[5].display == "2");
    assert(onlyFaonWord.fields[6].display == "6");

    const unsigned expected[] = {0xc99a, 0xc973, 0xc933, 0xc8f6, 0xc8b8, 0xc87b, 0xc83d, 0xc800};
    for (unsigned i = 0; i < 8; ++i) {
        const auto shot = decodeBoardPanelCapture(auxApply("", std::to_string(i+1), ""));
        assert(!shot.error && shot.fields.size() == 4);
        assert(std::stoul(shot.fields[2].raw.substr(shot.fields[2].raw.find('=') + 1), nullptr, 16) == expected[i]);
        assert(shot.fields[2].display == std::to_string(i + 1) && shot.fields[3].display == "6");
    }
    const auto invalidText = decodeBoardPanelCapture(auxApply("", "4294967297", ""));
    assert(!invalidText.error && invalidText.fields[2].raw == "0xbc/page0[0x28]=0xc99a");
    const auto qtNumber = decodeBoardPanelCapture(auxApply("", " +0007 ", ""));
    assert(!qtNumber.error && qtNumber.fields[2].display == "7");
    rejected(auxApply("4", "", ""));
    rejected(auxApply("4", "", R"(,"f2":[0,1,2,3,4,5,6,7,8,9,10,11,12,13])"));
    rejected(auxApply("4", "", f2Bytes.substr(0, f2Bytes.size()-1) + ",20]"));
    rejected(auxApply("", "8", R"(,"accepts_ehv_word":3)"));
    assert(simulateW790LoadlineEdit(base, {{"lineEdit_22","1"}}).error);
    assert(simulateW790LoadlineEdit(capture("faon-ehv-loadline-refresh", auxLoadlineReads(1,0)), {{"lineEdit_20","1"}}).error);
}

void separateClockReads() {
    const std::string mixed = R"({"fd1":[8,0,0,0,99],"fd0":[8,0,0,0,100]})";
    const auto clocks = decodeBoardPanelCapture(capture("clocks-refresh", mixed));
    assert(!clocks.error && clocks.fields.size() == 2);
    assert(clocks.fields[0].control == "d1_5" && clocks.fields[0].label == "CLK1");
    assert(clocks.fields[1].control == "d1_6" && clocks.fields[1].label == "CLK0");
    assert(clocks.fields[0].display == "100.503" && clocks.fields[1].display == "99.5025");
    assert(clocks.fields[0].visible && clocks.fields[1].visible);

    const auto zero = decodeBoardPanelCapture(capture("clocks-refresh",
        R"({"fd1":[0,0,0,0,0],"fd0":[0,0,0,0,80]})"));
    assert(!zero.error && zero.fields.size() == 2);
    assert(zero.fields[0].display == "inf" && zero.fields[1].display == "125");
    const auto noProbe = decodeBoardPanelCapture(capture("clocks-refresh",
        R"({"fd1":[0,0,0,0,100],"fd0":[0,0,0,0,80],"responds_at_d2":false})"));
    assert(!noProbe.error && noProbe.fields.size() == 2);
    // The W790 constructor shows both fields. Only tr5_mb2 consults this probe.
    assert(noProbe.fields[0].visible && noProbe.fields[1].visible);
    rejected(capture("clocks-refresh", R"({"fd1":[0,0,0,0,80],"fd0":[0,0,0,0]})"));
}
}

int main() {
    railReads();
    invalidReads();
    loadlineLevels();
    invalidLoadlineReads();
    faonEhvReadbacks();
    faonEhvApply();
    separateClockReads();
    std::cout << "W790 simulated panel refresh tests passed\n";
}
