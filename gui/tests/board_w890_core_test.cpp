// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_qt_number.h"

#include <array>
#include <cassert>
#include <iostream>
#include <string>

using namespace octool::core;

namespace {
BoardPanelResult vrm(const std::string &values, bool gnr = true, unsigned vendor = 0x8086) {
    return decodeBoardPanelCapture(
        "{\"schema\":1,\"board\":\"w890\",\"pci_vendor\":" + std::to_string(vendor) +
        ",\"gnr_sp\":" + (gnr ? "true" : "false") +
        ",\"action\":\"vrm-refresh\",\"inputs\":{\"gamer_values\":" + values + "}}");
}

void field(const BoardPanelResult &r, std::size_t i, const char *id, const char *label,
           const char *raw, const char *display) {
    const auto &f = r.fields.at(i);
    assert(f.control == id && f.label == label && f.raw == raw && f.display == display && f.visible);
}

void vrmFieldProjection() {
    // Vectors and original setCurrentIndex requests are pinned by replay-board-w890.py.
    const auto r = vrm("[12,24,1.23456789,2,165.9,35]");
    assert(!r.error && r.panel == "w890_vrm_module" && r.fields.size() == 7);
    field(r, 0, "comboBox", "IOut Scale", "2", "50%");
    field(r, 1, "comboBox_2", "Temp Scale", "165", "");
    field(r, 2, "comboBox_3", "DVID Slew Up", "5", "15mV/uS");
    field(r, 3, "comboBox_4", "DVID Slew Down", "10", "2.5 of Up");
    field(r, 4, "lineEdit", "VMin", "12", "12");
    field(r, 5, "lineEdit_2", "VMax", "24", "24");
    field(r, 6, "lineEdit_3", "Gamer LL Override MOhms", "1.23456789", "1.23457");

    const auto normal = vrm("[11.9,-23.8,1.25,3.9,1.5]");
    assert(!normal.error && normal.fields[0].display == "25%" && normal.fields[1].display == "50%");
    assert(normal.fields[2].display == "5mV/uS" && normal.fields[3].display == "Same as Up");
    assert(normal.fields[4].display == "11" && normal.fields[5].display == "-23");
    const auto negative = vrm("[1.9,-1.9,0.125,-2.5,-1.9]");
    assert(!negative.error && negative.fields[0].display.empty() && negative.fields[1].display.empty());
    assert(negative.fields[2].display == "40mV/uS" && negative.fields[3].display == "3.75 of Up");
    const auto overflow = vrm("[2147483648,-2147483649,0,0,2147483648]");
    assert(!overflow.error && overflow.fields[1].raw == "-2147483648");
    assert(overflow.fields[4].display == "-2147483648" && overflow.fields[5].display == "-2147483648");
}

void vrmFailures() {
    const char *shortArrays[] = {"[]", "[1]", "[1,2]", "[1,2,3]", "[1,2,3,4]"};
    const char *missing[] = {"0", "1", "3", "3", "4"};
    for (std::size_t i = 0; i < 5; ++i) {
        const auto r = vrm(shortArrays[i]);
        assert(r.error && r.fields.empty() && r.detail == std::string("return_gamer_values is missing index ") + missing[i]);
    }
    const std::string valid = "[11.9,-23.8,1.25,3.9,1.5]";
    for (const auto &r : {vrm(valid, false), vrm(valid, true, 0x1022),
                           vrm("[1,2,3,4,\"5\"]"), vrm("[1e999,2,3,4,5]")})
        assert(r.error && r.fields.empty());
}

void originalQtNumberFormatting() {
    // Actual QString::number(double, 'g', 6) from the reference ELF.
    struct Example { double value; const char *text; };
    const Example examples[] = {
        {123456.5, "123457"}, {-123456.5, "-123457"},
        {1.015625, "1.01563"}, {-1.015625, "-1.01563"},
        {1234565, "1.23457e+06"}, {999999.5, "1e+06"},
        {9.999995, "10"}, {-9.999995, "-10"},
        {0.00009999994, "9.99999e-05"}, {0.00009999995, "0.0001"},
        {999999.4, "999999"}, {1000000.0, "1e+06"}, {-0.0, "0"},
        {std::nextafter(123456.5, 0.0), "123456"}, {std::nextafter(123456.5, 123457.0), "123457"},
        {std::numeric_limits<double>::denorm_min(), "4.94066e-324"},
        {std::numeric_limits<double>::max(), "1.79769e+308"},
        {std::numeric_limits<double>::infinity(), "inf"}, {-std::numeric_limits<double>::infinity(), "-inf"}
    };
    for (const auto &example : examples) assert(boardQtNumber(example.value) == example.text);
    assert(vrm("[1,2,123456.5,0,0]").fields.at(6).display == "123457");
}

std::string ecPage(unsigned address, unsigned page, unsigned minimum, unsigned maximum,
                   const std::array<std::string, 4> &replies) {
    const std::string addressKey = "\",\"address\":" + std::to_string(address) + ",\"command\":";
    std::string capture = "{\"op\":\"write-byte" + addressKey + "0,\"value\":" + std::to_string(page) + "},"
        "{\"op\":\"read-word" + addressKey + "43,\"value\":" + std::to_string(minimum) + "},"
        "{\"op\":\"read-word" + addressKey + "36,\"value\":" + std::to_string(maximum) + "}";
    const std::string write = "{\"op\":\"write-block" + addressKey + "205,\"length\":4,\"bytes\":";
    const std::string read = "{\"op\":\"read-block" + addressKey + "205,\"length\":4,\"bytes\":";
    const unsigned selectors[] = {7, 1, 2, 5};
    for (std::size_t i = 0; i < replies.size(); ++i)
        capture += "," + write + "[0," + std::to_string(selectors[i]) + ",0,0]}," + read + replies[i] + "}";
    return capture;
}

std::string ecCapture(int exponent, const std::array<std::string, 4> &replies) {
    return "{\"schema\":1,\"board\":\"w890\",\"pci_vendor\":32902,\"gnr_sp\":true,"
        "\"action\":\"vrm-refresh\",\"inputs\":{\"ec_trace\":{\"controller_exponent\":" +
        std::to_string(exponent) + ",\"transactions\":[" + ecPage(160, 0, 64, 128, replies) +
        ",{\"op\":\"write-block\",\"address\":160,\"command\":205,\"length\":4,\"bytes\":[0,0,0,0]}]}}}";
}

void ecTraceProjectionAndFaults() {
    // The three vectors and four individual read failures replay vrm192c in six-w890.json.
    const std::array<std::string, 4> normal{{"[165,5,0,1]", "[173,1,2,0]", "[195,25,1,0]", "[89,4,186,0]"}};
    const auto r = decodeBoardPanelCapture(ecCapture(-7, normal));
    assert(!r.error && r.fields.size() == 7);
    field(r, 0, "comboBox", "IOut Scale", "2", "50%");
    field(r, 1, "comboBox_2", "Temp Scale", "1", "50%");
    field(r, 2, "comboBox_3", "DVID Slew Up", "1", "5mV/uS");
    field(r, 3, "comboBox_4", "DVID Slew Down", "0", "Same as Up");
    field(r, 4, "lineEdit", "VMin", "64", "500");
    field(r, 5, "lineEdit_2", "VMax", "128", "1000");
    field(r, 6, "lineEdit_3", "Gamer LL Override MOhms", "256", "5");
    const auto clamped = decodeBoardPanelCapture(ecCapture(-7, {{"[165,5,255,255]", normal[1],
                                                                  "[195,25,165,0]", "[89,4,83,0]"}}));
    assert(!clamped.error && clamped.fields[1].display.empty() && clamped.fields[6].display == "19.98");
    assert(clamped.fields[2].raw == "5" && clamped.fields[3].raw == "10");
    const auto extended = decodeBoardPanelCapture(ecCapture(-11, {{"[165,5,64,0,213]", "[173,1,2,0,213]",
                                                                   "[195,25,16,0,213]", "[89,4,250,0,213]"}}));
    assert(!extended.error && extended.fields[4].display == "31" && extended.fields[5].display == "62");
    assert(extended.fields[6].display == "1.25" && extended.fields[3].raw == "1");
    for (std::size_t i = 0; i < normal.size(); ++i) {
        auto truncated = normal;
        truncated[i] = "[165,5,0]";
        const auto full = ecCapture(-7, truncated);
        const std::string shortReply = "\"bytes\":[165,5,0]}";
        const auto cutoff = full.find(shortReply) + shortReply.size();
        const auto failure = decodeBoardPanelCapture(full.substr(0, cutoff) + "]}}}");
        assert(failure.error && failure.fields.empty() && failure.detail.find("missing index 3") != std::string::npos);
    }
    const std::string valid = ecCapture(-7, normal);
    const char *bad[][2] = {{"\"controller_exponent\":-7", "\"controller_exponent\":-33"},
                            {"\"controller_exponent\":-7", "\"controller_exponent\":0"},
                            {"\"address\":160", "\"address\":128"}, {"\"command\":43", "\"command\":36"},
                            {"\"length\":4", "\"length\":5"}, {"[0,2,0,0]", "[0,5,0,0]"},
                            {"[0,0,0,0]", "[0,1,0,0]"}, {"[165,5,0,1]", "[165,5,256,1]"},
                            {"\"ec_trace\":", "\"gamer_values\":[1,2,3,4,5],\"ec_trace\":"}};
    for (const auto &pair : bad) {
        auto wrong = valid;
        wrong.replace(wrong.find(pair[0]), std::string(pair[0]).size(), pair[1]);
        const auto result = decodeBoardPanelCapture(wrong);
        assert(result.error && result.fields.empty());
    }
}

void railProjectionAndReadOrder() {
    const std::string prefix =
        "{\"schema\":1,\"board\":\"w890\",\"pci_vendor\":32902,\"gnr_sp\":true,"
        "\"action\":\"rails-refresh\",\"inputs\":{\"reads\":[";
    const std::string pch =
        "{\"address\":34,\"command\":1,\"value\":1},{\"address\":34,\"command\":2,\"value\":129},";
    const std::string cpu =
        "{\"address\":32,\"command\":3,\"value\":255},{\"address\":32,\"command\":2,\"value\":2},";
    const std::string last = "{\"address\":32,\"command\":1,\"value\":131}";
    const auto r = decodeBoardPanelCapture(prefix + pch + cpu + last + "]}}");
    assert(!r.error && r.panel == "w890_mb" && r.fields.size() == 5);
    field(r, 0, "label_13", "PCH_V082", "129", "810");
    field(r, 1, "label_14", "PCH_V105", "1", "1060");
    field(r, 2, "label_16", "VNN Main", "255", "-250");
    field(r, 3, "label_20", "CPU 3.3V", "2", "3320");
    field(r, 4, "label_22", "PCH_V18A", "131", "1770");
    const auto reordered = decodeBoardPanelCapture(prefix + cpu + pch + last + "]}}");
    const auto failed = decodeBoardPanelCapture(prefix + pch + cpu +
        "{\"address\":32,\"command\":1,\"error\":5}]}}");
    assert(reordered.error && reordered.fields.empty());
    assert(failed.error && failed.fields.empty());
}

void dualVectors() {
    const std::string prefix = "{\"schema\":1,\"board\":\"w890\",\"pci_vendor\":32902,\"gnr_sp\":true,"
        "\"action\":\"vrm-dual-refresh\",\"inputs\":{\"gamer_values\":";
    const auto decode = [&](const std::string &matrix) { return decodeBoardPanelCapture(prefix + matrix + "}}"); };
    const std::string faon = "[11,22,1.25,2,52,239]";
    const std::string fivra = "[31,42,2.5,1,1,182]";
    const auto r = decode("[" + faon + "," + fivra + "]");
    assert(!r.error && r.panel == "w890_vrm_module" && r.fields.size() == 14);
    field(r, 0, "comboBox_13", "FAON_1.0v_In / IOut Scale", "2", "50%");
    field(r, 1, "comboBox_5", "FIVRA_1.8V_In / IOut Scale", "1", "75%");
    field(r, 2, "comboBox_14", "FAON_1.0v_In / Temp Scale", "52", "");
    field(r, 3, "comboBox_6", "FIVRA_1.8V_In / Temp Scale", "1", "50%");
    field(r, 4, "comboBox_15", "FAON_1.0v_In / DVID Slew Up", "4", "12.5mV/uS");
    field(r, 5, "comboBox_7", "FIVRA_1.8V_In / DVID Slew Up", "6", "17.5mV/uS");
    field(r, 6, "comboBox_16", "FAON_1.0v_In / DVID Slew Down", "3", "0.75 of Up");
    field(r, 7, "comboBox_8", "FIVRA_1.8V_In / DVID Slew Down", "11", "2.75 of Up");
    field(r, 8, "lineEdit_10", "FAON_1.0v_In / VMin", "11", "11");
    field(r, 9, "lineEdit_11", "FAON_1.0v_In / VMax", "22", "22");
    field(r, 10, "lineEdit_12", "FAON_1.0v_In / Gamer LL Override MOhms", "1.25", "1.25");
    field(r, 11, "lineEdit_4", "FIVRA_1.8V_In / VMin", "31", "31");
    field(r, 12, "lineEdit_5", "FIVRA_1.8V_In / VMax", "42", "42");
    field(r, 13, "lineEdit_6", "FIVRA_1.8V_In / Gamer LL Override MOhms", "2.5", "2.5");
    const auto extra = decode("[[11,22,1.25,2,52]," + fivra + ",[]]");
    assert(!extra.error && extra.fields.size() == 14 && extra.fields[4].raw == "4" && extra.fields[5].raw == "6");
    for (const auto &bad : {decode("[]"), decode("[" + faon + "]"), decode("[[]," + fivra + "]"),
                           decode("[" + faon + ",[31,42,2.5,1,1]]"), decode("[" + faon + "," + fivra + ",4]"),
                           decode(faon), vrm("[" + faon + "," + fivra + "]")})
        assert(bad.error && bad.fields.empty());
    // Row 1 index 0 is checked before row 0 index 1.
    assert(decode("[[1],[]]").detail.find("row 1 is missing index 0") != std::string::npos);
}

void dualEc() {
    const std::array<std::string, 4> left{{"[144,7,64,0]", "[144,1,2,0]", "[144,2,52,0]", "[144,5,239,0]"}};
    const std::array<std::string, 4> right{{"[145,7,128,0]", "[145,1,1,0]", "[145,2,1,0]", "[145,5,182,0]"}};
    const std::string prefix = "{\"schema\":1,\"board\":\"w890\",\"pci_vendor\":32902,\"gnr_sp\":true,"
        "\"action\":\"vrm-dual-refresh\",\"inputs\":{\"ec_trace\":{\"controller_exponents\":[-7,-8],"
        "\"transactions\":[{\"op\":\"write-ecram\",\"bank\":0,\"index\":4,\"value\":0},";
    const std::string start = prefix + ecPage(164, 0, 64, 128, left) + ",";
    const std::string finish = ",{\"op\":\"write-ecram\",\"bank\":0,\"index\":4,\"value\":2}]}}}";
    const auto r = decodeBoardPanelCapture(start + ecPage(164, 1, 32, 192, right) + finish);
    assert(!r.error && r.fields.size() == 14);
    field(r, 8, "lineEdit_10", "FAON_1.0v_In / VMin", "64", "500");
    field(r, 9, "lineEdit_11", "FAON_1.0v_In / VMax", "128", "1000");
    field(r, 11, "lineEdit_4", "FIVRA_1.8V_In / VMin", "32", "125");
    field(r, 12, "lineEdit_5", "FIVRA_1.8V_In / VMax", "192", "750");
    assert(r.fields[4].raw == "4" && r.fields[5].raw == "6" && r.fields[13].display == "2.5");
    for (auto i = 0u; i < 8; ++i) {
        auto first = left, second = right;
        (i < 4 ? first : second)[i % 4] = "[144,0,1]";
        const auto full = prefix + ecPage(164, 0, 64, 128, first) + "," + ecPage(164, 1, 32, 192, second);
        const std::string shortRead = "[144,0,1]}";
        const auto cut = decodeBoardPanelCapture(full.substr(0, full.find(shortRead) + shortRead.size()) + "]}}}");
        assert(cut.error && cut.fields.empty() && cut.detail.find("missing index 3") != std::string::npos);
    }
    const auto valid = start + ecPage(164, 1, 32, 192, right) + finish;
    const char *invalid[][2] = { {"vrm-dual-refresh", "vrm-refresh"}, {"[-7,-8]", "[-7]"}, {"[-7,-8]", "[-7,0]"},
        {"\"address\":164", "\"address\":160"}, {"\"value\":1},{\"op\":\"read-word", "\"value\":0},{\"op\":\"read-word"},
        {"[0,5,0,0]", "[0,0,0,0]"}, {"\"index\":4", "\"index\":5"}, {"\"value\":2}]}}}", "\"value\":0}]}}}"} };
    for (const auto &pair : invalid) {
        auto text = valid;
        text.replace(text.find(pair[0]), std::string(pair[0]).size(), pair[1]);
        const auto bad = decodeBoardPanelCapture(text);
        assert(bad.error && bad.fields.empty());
    }
}

void ehvSinglePage() {
    const std::string prefix = "{\"schema\":1,\"board\":\"w890\",\"pci_vendor\":32902,\"gnr_sp\":true,"
                               "\"action\":\"vrm-ehv-refresh\",\"inputs\":";
    const std::string row = "[11.9,22.7,1.25,2.9,52.75,186]";
    const auto vector = [&](unsigned selector, const std::string &reply) {
        return decodeBoardPanelCapture(prefix + "{\"selector\":" + std::to_string(selector) +
                                       ",\"gamer_values\":" + reply + "}}");
    };
    const auto r = vector(0x78e, row);
    assert(!r.error && r.fields.size() == 7 && r.panel == "w890_vrm_module");
    field(r, 0, "comboBox_9", "EHV_1.8v_In / IOut Scale", "2", "50%");
    field(r, 1, "comboBox_10", "EHV_1.8v_In / Temp Scale", "52", "");
    field(r, 2, "comboBox_11", "EHV_1.8v_In / DVID Slew Up", "4", "12.5mV/uS");
    field(r, 3, "comboBox_12", "EHV_1.8v_In / DVID Slew Down", "3", "0.75 of Up");
    field(r, 4, "lineEdit_7", "EHV_1.8v_In / VMin", "11.9", "11");
    field(r, 5, "lineEdit_8", "EHV_1.8v_In / VMax", "22.7", "22");
    field(r, 6, "lineEdit_9", "EHV_1.8v_In / Gamer LL Override MOhms", "1.25", "1.25");
    const auto minimal = vector(0x78e, "[11.9,22.7,1.25,2.9,52.75]");
    assert(!minimal.error && minimal.fields[2].raw == "4" && minimal.fields[3].raw == "3");
    for (const auto &failure : {vector(0x78c, row), vector(0x78d, row), vector(0x78e, "[1,2,3,4]"),
                               vector(0x78e, "[" + row + "," + row + "]"),
                               decodeBoardPanelCapture(prefix + "{\"gamer_values\":" + row + "}}")})
        assert(failure.error && failure.fields.empty());

    const std::string body = "{\"ec_trace\":{\"controller_exponent\":-8,\"transactions\":["
                             "{\"op\":\"write-ecram\",\"bank\":0,\"index\":4,\"value\":0},";
    const std::array<std::string, 4> replies{{"[152,7,64,1]", "[152,1,3,0]", "[152,2,52,0]", "[152,5,186,0]"}};
    const std::string clear = ",{\"op\":\"write-block\",\"address\":168,\"command\":205,\"length\":4,\"bytes\":[0,0,0,0]}";
    const std::string resume = ",{\"op\":\"write-ecram\",\"bank\":0,\"index\":4,\"value\":2}]}}}";
    const std::string ec = prefix + body + ecPage(168, 0, 72, 192, replies);
    const auto raw = decodeBoardPanelCapture(ec + clear + resume);
    assert(!raw.error && raw.fields.size() == 7);
    field(raw, 4, "lineEdit_7", "EHV_1.8v_In / VMin", "72", "281");
    field(raw, 5, "lineEdit_8", "EHV_1.8v_In / VMax", "192", "750");
    field(raw, 6, "lineEdit_9", "EHV_1.8v_In / Gamer LL Override MOhms", "320", "6.25");
    assert(raw.fields[0].display == "25%" && raw.fields[2].raw == "4" && raw.fields[3].raw == "3");
    for (std::size_t i = 0; i < replies.size(); ++i) {
        const auto cutoff = ec.find(replies[i]);
        const auto shortRead = decodeBoardPanelCapture(ec.substr(0, cutoff) + "[152,0,1]}]}}}");
        assert(shortRead.error && shortRead.fields.empty() && shortRead.detail.find("missing index 3") != std::string::npos);
    }
    for (const auto &wrong : {ec + resume, ec + clear + "]}}}",
                             prefix + body + ecPage(160, 0, 72, 192, replies) + clear + resume,
                             prefix + body + ecPage(164, 0, 72, 192, replies) + clear + resume,
                             prefix + body + ecPage(168, 1, 72, 192, replies) + clear + resume}) {
        const auto failure = decodeBoardPanelCapture(wrong);
        assert(failure.error && failure.fields.empty());
    }
    for (const auto &oldAction : {"vrm-refresh", "vrm-dual-refresh"}) {
        for (const auto &newInput : {std::string("{\"selector\":1934,\"gamer_values\":") + row + "}}",
                                    body + ecPage(168, 0, 72, 192, replies) + clear + resume}) {
            auto old = prefix;
            old.replace(old.find("vrm-ehv-refresh"), std::string("vrm-ehv-refresh").size(), oldAction);
            const auto failure = decodeBoardPanelCapture(old + newInput);
            assert(failure.error && failure.fields.empty());
        }
    }
}
}

int main() {
    ehvSinglePage();
    dualVectors();
    dualEc();
    ecTraceProjectionAndFaults();
    originalQtNumberFormatting();
    vrmFieldProjection();
    vrmFailures();
    railProjectionAndReadOrder();
    std::cout << "W890 single and dual VRM fields, EC rails, range checks and platform boundaries passed\n";
}
