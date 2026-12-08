// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "tr5_first_apply.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

using namespace octool::core;

namespace {
const std::array<const char *, 6> phases{{"stop", "page", "page-status", "word", "word-status", "restore"}};
const std::array<unsigned, 6> emitted{{0, 1, 2, 2, 3, 3}};
const char *frameNames[] = {"stop", "page", "word", "restore"};
unsigned cases = 0;

void append(std::string &out, const std::string &value, const char *separator = " ") {
    if (!out.empty()) out += separator;
    out += value;
}

std::string priorDisplay() {
    std::string out;
    for (const auto &control : tr5FirstControls())
        append(out, std::string("\"") + control.readbackControl + "\":\"previous " + control.readbackControl + "\"", ",");
    return out + R"(,"d1_5":"previous d1_5","d1_6":"previous d1_6","label_20":"previous label_20","label_27":"previous label_27","checkBox":"false")";
}

std::string priorEdits() {
    std::string out;
    for (const auto &control : tr5FirstControls())
        append(out, std::string("\"") + control.control + "\":\"kept " + control.control + "\"", ",");
    return out;
}

struct Capture {
    bool wrx = false, alternate = false, d2 = false;
    bool accepted[2] = {true, true};
    std::string first = "4", second = "7", mode = "165";
    std::string wait, statuses, edits = priorEdits(), refreshWait;
    bool withRefresh = true;
    std::string action = "loadline-apply";
    void setWait(unsigned channel, const char *phase) {
        wait = "{\"channel\":" + std::to_string(channel) + ",\"phase\":\"" + phase + "\"}";
    }
    std::string json() const {
        const std::string board = wrx ? "wrx90e" : "trx50";
        const std::string dmi = wrx ? "Pro WS WRX90E-SAGE SE" : "Pro WS TRX50-SAGE WIFI";
        std::string out = "{\"schema\":1,\"board\":\"" + board + "\",\"dmi_product\":\"" + dmi +
            "\",\"pci_vendor\":4130,\"action\":\"" + action + "\",\"inputs\":{\"probe_status\":" +
            (alternate ? "0" : "1") + ",\"vcore0\":\"" + first + "\",\"vcore1\":\"" + second + "\",\"devices\":[";
        out += std::string("{\"raw\":51395,\"accepts_write\":") + (accepted[0] ? "true" : "false") +
            "},{\"raw\":51253,\"accepts_write\":" + (accepted[1] ? "true" : "false") + "}]";
        if (!mode.empty()) out += ",\"initial_ec_mode\":" + mode;
        if (!wait.empty()) out += ",\"write_wait\":" + wait;
        if (!statuses.empty()) out += ",\"write_statuses\":" + statuses;
        if (!edits.empty()) out += ",\"prior_edits\":{" + edits + "}";
        if (withRefresh) {
            out += R"(,"ec_selector0":[1,2,1,0,7],"ec_selectors":{"1":[0,10,2,0,1],"2":[0,39,1,255,255],"3":[0,1,1,0,2],"4":[1,0,3]},"smb_22":{"1":129,"2":130},"enable_ec":{"58":170,"5c":255,"59":187,"5d":0})";
            if (refreshWait == "Enable") out += R"(,"enable_wait":{"phase":"refresh","reg":93})";
            out += R"(,"full_refresh":{"fd1":[16,0,0,0,99],"fd0":[16,0,0,0,49],"responds_at_d2":)";
            out += d2 ? "true" : "false";
            if (!refreshWait.empty() && refreshWait != "Enable") out += ",\"wait\":" + refreshWait;
            out += ",\"prior_display\":{" + priorDisplay() + "}}";
        }
        return out + "}}";
    }
};

const BoardPanelField *find(const BoardPanelResult &r, const std::string &label) {
    const auto iter = std::find_if(r.fields.begin(), r.fields.end(), [&](const BoardPanelField &f) { return f.label == label; });
    return iter == r.fields.end() ? nullptr : &*iter;
}

const BoardPanelField &field(const BoardPanelResult &r, const std::string &label) {
    const auto *f = find(r, label);
    assert(f);
    return *f;
}

void pendingMatrix() {
    for (bool wrx : {false, true}) for (bool alternate : {false, true}) {
        Capture c;
        c.wrx = wrx;
        c.alternate = alternate;
        c.d2 = !wrx;
        for (unsigned mask = 0; mask < 4; ++mask) {
            c.accepted[0] = (mask & 1) != 0;
            c.accepted[1] = (mask & 2) != 0;
            for (unsigned channel = 0; channel < 2; ++channel) for (std::size_t cut = 0; cut < phases.size(); ++cut) {
                c.setWait(channel, phases[cut]);
                const auto r = decodeBoardPanelCapture(c.json());
                assert(!r.error && r.panel == "tr5_mb2" && r.firstEnableReadback == -1);
                assert(r.vcore0Input == "4" && r.vcore1Input == "7" && !find(r, "Write"));
                assert(field(r, "Pending load-line write").raw == "VCore" + std::to_string(channel) + " " + phases[cut]);
                const unsigned count = channel * 4 + emitted[cut];
                std::string frames;
                for (unsigned i = 0; i < count; ++i) append(frames, frameNames[i % 4]);
                assert(field(r, "Submitted write frames").display == frames);
                const std::string mode = cut ? "0" : (channel ? "2" : "165");
                assert(field(r, "EC mode").display == mode);
                const bool word0 = count >= 3, word1 = count >= 7;
                assert((find(r, "VCore0 LL write") != nullptr) == word0);
                assert((find(r, "VCore1 LL write") != nullptr) == word1);
                const std::string raw0 = (alternate ? "0xac" : "0x88") + std::string("[0x28]=");
                const std::string raw1 = (alternate ? "0xb0" : "0xa0") + std::string("[0x28]=");
                assert(field(r, "VCore0 stored word").raw == raw0 + (word0 && c.accepted[0] ? "0xc88c" : "0xc8c3"));
                assert(field(r, "VCore1 stored word").raw == raw1 + (word1 && c.accepted[1] ? "0xc81c" : "0xc835"));
                unsigned displays = 0, firstEdits = 0;
                for (const auto &f : r.fields) {
                    if (f.raw == "Previous display") {
                        assert(f.display == (f.control == "checkBox" ? "false" : "previous " + f.control));
                        assert(f.visible == (f.control != "d1_6" || c.d2));
                        ++displays;
                    } else if (f.raw == "Previous edit") {
                        assert(f.display == "kept " + f.control);
                        ++firstEdits;
                    }
                }
                assert(displays == 17 && firstEdits == 12);
                assert(field(r, "VCore0 edit").display == "4" && field(r, "VCore1 edit").display == "7");
                ++cases;
            }
        }
    }
}

void prefixes() {
    Capture c;
    c.withRefresh = false;
    c.first.clear();
    c.setWait(1, "stop");
    auto r = decodeBoardPanelCapture(c.json());
    assert(!r.error && field(r,"EC mode").display == "165" && field(r,"Submitted write frames").display.empty());
    ++cases;
    c.mode.clear();
    r = decodeBoardPanelCapture(c.json());
    assert(!r.error && field(r, "EC mode").display == "Not captured");
    ++cases;
    c.mode = "165";
    r = simulateBoardLoadlineEdit(c.json(), "", "");
    assert(!r.error && field(r, "Write").display == "Applied!" && field(r, "EC mode at dialog").display == "165");
    ++cases;
    c.wait.clear();
    c.first = "4";
    c.second = "7";
    for (const char *op : {"page", "word"}) {
        for (unsigned busy : {0u, 49u, 50u, 51u, 52u}) {
            std::string values;
            for (unsigned i = 0; i < busy; ++i) append(values, "0", ",");
            if (busy < 52) append(values, "159", ",");
            if (busy == 50) append(values, "128", ",");
            c.statuses = std::string("{\"1\":{\"") + op + "\":[" + values + "]}}";
            r = decodeBoardPanelCapture(c.json());
            assert(!r.error && field(r, "EC mode at dialog").display == "2" && find(r, "Write"));
            std::string expected = "stop page word restore stop page";
            if (busy == 50 && std::string(op) == "page") expected += " page";
            expected += " word";
            if (busy == 50 && std::string(op) == "word") expected += " word";
            assert(field(r, "Submitted write frames").display == expected + " restore");
            ++cases;
        }
        c.statuses = std::string("{\"1\":{\"") + op + "\":[0,0]}}";
        r = decodeBoardPanelCapture(c.json());
        assert(!r.error && !find(r, "Write") && field(r, "EC mode").display == "0");
        assert(field(r, "Pending load-line write").raw == std::string("VCore1 ") + op + "-status");
        assert((find(r, "VCore1 LL write") != nullptr) == (std::string(op) == "word"));
        ++cases;
    }
}

void invalidCaptures() {
    const auto invalid = [](const Capture &c) {
        const auto r = decodeBoardPanelCapture(c.json());
        assert(r.error && r.fields.empty());
        ++cases;
    };
    Capture c;
    for (const char *wait : {R"({"channel":2,"phase":"stop"})", R"({"channel":1,"phase":"Stop"})",
            R"({"channel":1,"phase":"word","another":0})", R"({"channel":true,"phase":"page"})"}) {
        c.wait = wait;
        invalid(c);
    }
    c.setWait(0, "word");
    c.first.clear();
    invalid(c);
    c.first = "4";
    c.action = "loadline-refresh";
    invalid(c);
    c.action = "loadline-apply";
    c.mode = "256";
    invalid(c);
    c.mode = "0";
    c.edits = R"("unknown":"0")";
    invalid(c);
    c.edits.clear();
    c.wait.clear();
    for (const char *statuses : {R"({"2":{"page":[]}})", R"({"0":{"read":[]}})", R"({"0":{"word":[128,0]}})",
            R"({"0":{"word":[300]}})", R"({"0":{"word":"0"}})"}) {
        c.statuses = statuses;
        invalid(c);
    }
}

using capture_json::Json;

std::string statusSequences(const Json &groups) {
    std::array<std::string, 2> lanes;
    for (const auto &entry : groups.members) {
        const auto &key = entry.first;
        assert(key.size() >= 12 && key.compare(0, 4, "lane") == 0 && (key[4] == '0' || key[4] == '1'));
        const auto end = key.find("-status", 6);
        assert(end != std::string::npos);
        const auto command = key.substr(6, end - 6);
        std::string bytes;
        for (const auto &group : entry.second.items) {
            const auto byte = std::stoul(group.items.at(0).text, nullptr, 0);
            const auto copies = capture_json::uint(group.items.at(1), 1000);
            for (unsigned i = 0; i < copies; ++i) append(bytes, std::to_string(byte), ",");
        }
        append(lanes[key[4] == '0' ? 0 : 1], "\"" + command + "\":[" + bytes + "]", ",");
    }
    std::string out;
    for (std::size_t lane = 0; lane < lanes.size(); ++lane)
        if (!lanes[lane].empty()) append(out, "\"" + std::to_string(lane) + "\":{" + lanes[lane] + "}", ",");
    return "{" + out + "}";
}

void compareOriginal(const char *path) {
    std::ifstream file(path, std::ios::binary);
    assert(file.good());
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto report = capture_json::Parser(text, 512 * 1024, 65536).parse();
    assert(report.at("source_elf_sha256").text == "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10");
    const auto &samples = report.at("cases").items;
    assert(samples.size() == 68);
    const std::map<std::string, std::string> refreshes{
        {"FD1:e7", R"({"clock":"fd1","reg":231})"}, {"FD0:e4", R"({"clock":"fd0","reg":228})"},
        {"S2:08", R"({"selector":2,"reg":8})"}, {"SMB:ac:28", R"({"address":172,"reg":40})"},
        {"SMB:b0:28", R"({"address":176,"reg":40})"}, {"Enable", "Enable"}
    };
    for (const auto &sample : samples) {
        Capture c;
        c.wrx = sample.at("board").text == "wrx90e";
        c.alternate = sample.at("addresses").items.at(0).text == "0xac";
        c.d2 = !c.wrx;
        c.first = sample.at("edits").items.at(0).text;
        c.second = sample.at("edits").items.at(1).text;
        for (const auto &rejected : sample.at("refused_words").items)
            c.accepted[capture_json::uint(rejected, 1)] = false;
        const auto &wait = sample.at("write_wait");
        if (wait.kind != Json::Null) c.setWait(capture_json::uint(wait.items.at(0), 1), wait.items.at(1).text.c_str());
        const auto &refresh = sample.at("refresh_wait");
        if (refresh.kind != Json::Null) c.refreshWait = refreshes.at(refresh.text);
        c.statuses = statusSequences(sample.at("supplied_status_byte_runs"));
        const auto r = decodeBoardPanelCapture(c.json());
        assert(!r.error);
        const bool notice = sample.at("Apply_notice").text == "true";
        assert((find(r, "Write") != nullptr) == notice);
        std::string frames;
        std::array<std::string, 2> words{{"0xc8c3", "0xc835"}};
        for (const auto &frame : sample.at("write_frames").items) append(frames, frame.items.at(1).text);
        assert(field(r, "Submitted write frames").display == frames);
        for (const auto &f : r.fields) {
            if (f.display != "Accepted by simulation") continue;
            assert(f.label == "VCore0 LL write" || f.label == "VCore1 LL write");
            words[f.label == "VCore0 LL write" ? 0 : 1] = f.raw.substr(f.raw.find('=') + 1);
        }
        for (std::size_t i = 0; i < words.size(); ++i) assert(words[i] == sample.at("device_words").items.at(i).text);
        const auto mode = field(r, notice ? "EC mode at dialog" : "EC mode").display;
        assert(mode == sample.at(notice ? "EC_4_00_at_notice" : "EC_4_00_at_end").text);
        unsigned retained = 0;
        for (const auto &f : r.fields) if (f.raw == "Previous display") ++retained;
        assert(retained == capture_json::uint(sample.at("retained_count"), 17));
    }
    std::cout << samples.size() << " original TR5 second-button captures matched\n";
}
}

int main(int argc, char **argv) {
    pendingMatrix();
    prefixes();
    invalidCaptures();
    std::cout << cases << " TR5 load-line write-stage simulation cases passed\n";
    if (argc == 2) compareOriginal(argv[1]);
}
