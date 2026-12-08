// SPDX-License-Identifier: GPL-2.0-only
#include "r4_w790_b.h"
#include "bounded_json.h"

#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace octool::core;
using capture_json::Json;

namespace {
unsigned positiveCases = 0, negativeCases = 0;
const char *const names[] = {"lineEdit_6", "lineEdit_7", "lineEdit_8"};

Json inputs() {
    return capture_json::Parser(R"({"edits":{"lineEdit_6":"","lineEdit_7":"","lineEdit_8":""},
        "device":{"reads":[{"address":34,"command":1,"value":131},{"address":34,"command":2,"value":4},
        {"address":34,"command":3,"value":128}],"accepts_writes":[true,true,true]}})").parse();
}

Json stringValue(const std::string &s) { Json v; v.kind = Json::String; v.text = s; return v; }

BoardPanelResult run(const Json &in, const std::map<std::string, std::string> *overrides = nullptr,
                     std::map<std::string, std::string> *form = nullptr) {
    BoardPanelResult result;
    auto effective = decodeW790RailsApply(in, result, overrides);
    if (form) form->swap(effective);
    assert(result.panel == "w790_mb" && result.error == 0);
    ++positiveCases;
    return result;
}

void rejects(const Json &in, const std::map<std::string, std::string> *overrides = nullptr) {
    BoardPanelResult result;
    try { decodeW790RailsApply(in, result, overrides); }
    catch (const std::invalid_argument &) { assert(result.fields.empty()); ++negativeCases; return; }
    assert(false && "malformed capture accepted");
}

void conversion() {
    struct Row {
        std::string edit;
        unsigned linuxByte, windowsByte;
        int linuxLabel, windowsLabel;
    };
    const Row rows[] = {
        {"0", 210, 210, 0, 0}, {"79", 202, 202, 80, 80}, {"810", 129, 129, 810, 810},
        {"819", 128, 128, 820, 820}, {"820", 0, 0, 820, 820}, {"829", 0, 0, 820, 820},
        {"830", 1, 1, 830, 830}, {"1800", 98, 98, 1800, 1800}, {"1801", 98, 98, 1800, 1800},
        {"2090", 127, 98, 2090, 1800}, {"2100", 128, 98, 820, 1800}, {"2110", 129, 98, 810, 1800},
        {"3370", 255, 98, -450, 1800}, {"3380", 0, 98, 820, 1800},
        {"2147483647", 122, 98, 2040, 1800}, {"2147483648", 158, 98, 520, 1800},
        {"4294967295", 210, 98, 0, 1800}, {"4294967296", 210, 210, 0, 0},
        {"bad", 210, 210, 0, 0}, {"-830", 210, 210, 0, 0}, {"830.0", 210, 210, 0, 0},
        {"0x33e", 210, 210, 0, 0}, {std::string("830\0", 4), 210, 210, 0, 0}, {" ", 210, 210, 0, 0},
        {u8"\u00a0+000830\u3000", 1, 1, 830, 830}, {u8"\uff18\uff13\uff10", 210, 210, 0, 0}
    };
    for (const auto &row : rows) for (bool windows : {false, true}) {
        auto in = inputs();
        in.members["source_build"] = stringValue(windows ? "windows-1506" : "linux-1506");
        in.members["edits"].members[names[0]] = stringValue(row.edit);
        std::map<std::string, std::string> effective;
        const auto result = run(in, nullptr, &effective);
        const auto &f = result.fields;
        assert(f.size() == 5 && effective.at(names[0]) == row.edit);
        assert(f[0].control == names[0] && f[0].display == "Accepted by simulation");
        assert(f[1].control == "pushButton" && f[1].display == "Applied!");
        assert(f[2].control == "label_13" && f[2].raw == std::to_string(windows ? row.windowsByte : row.linuxByte));
        assert(f[2].display == std::to_string(windows ? row.windowsLabel : row.linuxLabel));
        assert(f[3].control == "label_14" && f[3].raw == "4" && f[3].display == "1090");
        assert(f[4].control == "label_16" && f[4].raw == "128" && f[4].display == "1020");
    }
}

void orderedWrites() {
    const char *const text[] = {"2100", "1049", "1047"};
    const char *const acceptedText[] = {"820", "1050", "1040"};
    const char *const oldText[] = {"790", "1090", "1020"};
    const char *const transfers[] = {"SMB[0x22 cmd=0x01]=0x80", "SMB[0x22 cmd=0x02]=0x80",
                                     "SMB[0x22 cmd=0x03]=0x02"};
    // Independent empty-edit and refusal masks distinguish skipped, attempted and persisted writes.
    for (unsigned present = 0; present < 8; ++present) for (unsigned accepted = 0; accepted < 8; ++accepted) {
        auto in = inputs();
        for (unsigned i = 0; i < 3; ++i) {
            in.members["edits"].members[names[i]] = stringValue(present & (1u << i) ? text[i] : "");
            in.members["device"].members["accepts_writes"].items[i].text = accepted & (1u << i) ? "true" : "false";
        }
        const auto result = run(in);
        const auto &f = result.fields;
        std::size_t next = 0;
        for (unsigned i = 0; i < 3; ++i) {
            if (!(present & (1u << i))) continue;
            assert(f[next].control == names[i] && f[next].raw == transfers[i]);
            assert(f[next++].display == ((accepted & (1u << i)) ? "Accepted by simulation" : "Rejected by simulation"));
        }
        assert(f[next].control == "pushButton" && f[next].label == "Write" && f[next].display == "Applied!");
        assert(f.size() == next + 4);
        for (unsigned i = 0; i < 3; ++i)
            assert(f[next + 1 + i].display == ((present & accepted & (1u << i)) ? acceptedText[i] : oldText[i]));
    }
}

void editOverrides() {
    auto in = inputs();
    in.members["device"].members.erase("accepts_writes");
    in.members["edits"].members[names[0]] = stringValue("830");
    in.members["edits"].members[names[1]] = stringValue("1050");
    const std::map<std::string, std::string> edits{{names[0], ""}, {names[2], "1060"}};
    std::map<std::string, std::string> effective;
    const auto changed = run(in, &edits, &effective);
    assert(changed.fields.size() == 6 && effective.at(names[0]).empty() && effective.at(names[2]) == "1060");
    assert(changed.fields[0].control == names[1] && changed.fields[1].control == names[2]);
    assert(changed.fields[3].display == "790" && changed.fields[4].display == "1050" && changed.fields[5].display == "1060");
    const auto original = run(in);
    assert(original.fields[0].control == names[0] && original.fields[3].display == "830" && original.fields[5].display == "1020");
    // All three Windows rails use the same ceiling, with distinct bases and commands.
    in.members["source_build"] = stringValue("windows-1506");
    for (const char *name : names) in.members["edits"].members[name] = stringValue("2147483648");
    const auto windows = run(in);
    assert(windows.fields[0].raw == "SMB[0x22 cmd=0x01]=0x62" && windows.fields[1].raw == "SMB[0x22 cmd=0x02]=0x4b");
    assert(windows.fields[2].raw == "SMB[0x22 cmd=0x03]=0x4e");
    assert(windows.fields[4].display == "1800" && windows.fields[5].display == "1800" && windows.fields[6].display == "1800");
}

Json sample(unsigned byte) {
    Json v; v.kind = Json::Number; v.text = std::to_string(byte); return v;
}

Json pollingInputs(const std::vector<unsigned> &status, unsigned dataByte = 253) {
    auto in = inputs();
    in.members["edits"].members[names[1]] = stringValue("1080");
    auto &poll = in.members["device"].members["ec_polling"];
    poll = capture_json::Parser(R"({"write":[null,{"status":[]},null],"read":[null,{"status":[],"data_reg4":0},null]})").parse();
    auto &write = poll.members["write"].items[1];
    auto &read = poll.members["read"].items[1];
    for (auto byte : status) write.members["status"].items.push_back(sample(byte));
    read.members["status"] = write.members["status"];
    read.members["data_reg4"] = sample(dataByte);
    return in;
}

void polling() {
    struct Row {
        unsigned busy, ready;
        const char *counts;
    };
    const Row cases[] = {{0, 1, "requests=1 status_reads=1 sleep_calls_100=0"},
                         {49, 1, "requests=1 status_reads=50 sleep_calls_100=49"},
                         {50, 2, "requests=2 status_reads=52 sleep_calls_100=50"},
                         {51, 1, "requests=1 status_reads=52 sleep_calls_100=51"},
                         {52, 0, "requests=1 status_reads=52 sleep_calls_100=51"}};
    for (const auto &row : cases) {
        std::vector<unsigned> status(row.busy, 127);
        status.insert(status.end(), row.ready, 128);
        const auto in = pollingInputs(status);
        const auto result = run(in);
        const auto &f = result.fields;
        assert(f.size() == 7 && f[0].control == names[1] && f[0].raw == "SMB[0x22 cmd=0x02]=0x03");
        assert(f[1].label == "PCH_V105 write poll" && f[1].raw == row.counts);
        assert(f[2].control == "pushButton" && f[2].display == "Applied!");
        assert(f[3].label == "PCH_V105 read poll" && f[3].raw == row.counts);
        assert(f[1].display == f[3].display && f[3].display == (row.ready ? "Ready" : "Status timed out"));
        assert(f[5].control == "label_14" && f[5].raw == "253" && f[5].display == "-200");
    }
    rejects(pollingInputs({}));
    rejects(pollingInputs(std::vector<unsigned>(51, 0)));
    rejects(pollingInputs({128, 128}));
    rejects(pollingInputs({256}));
    rejects(pollingInputs({128}, 256));
    auto in = pollingInputs({128});
    in.members["source_build"] = stringValue("windows-1506");
    rejects(in);
    in = pollingInputs({128});
    in.members["device"].members["ec_polling"].members["read"].items.pop_back();
    rejects(in);
    in = pollingInputs({128});
    in.members["device"].members["ec_polling"].members["read"].items[1].members.erase("data_reg4");
    rejects(in);
    in = pollingInputs({128});
    in.members["device"].members["ec_polling"].members["write"].items[1].members["data_reg4"] = sample(0);
    rejects(in);
    in = pollingInputs({128});
    const std::map<std::string, std::string> cleared{{names[1], ""}};
    rejects(in, &cleared);
    in.members["edits"].members[names[1]] = stringValue("");
    rejects(in);
}

void invalidCaptures() {
    auto in = inputs();
    in.members["source_build"] = stringValue("latest");
    rejects(in);
    in.members["source_build"] = Json{};
    rejects(in);
    in = inputs();
    auto &reads = in.members["device"].members["reads"].items;
    std::swap(reads[0], reads[1]);
    rejects(in);
    std::swap(reads[0], reads[1]);
    reads[1].members["address"].text = "32";
    rejects(in);
    reads[1].members["address"].text = "34";
    reads[2].members["value"].text = "256";
    rejects(in);
    reads[2].members["value"].text = "128";
    reads[2].members.erase("value");
    rejects(in);
    reads.pop_back();
    rejects(in);
    in = inputs();
    auto &outcomes = in.members["device"].members["accepts_writes"].items;
    outcomes[1] = stringValue("false");
    rejects(in);
    outcomes.pop_back();
    rejects(in);
    in = inputs();
    in.members["edits"].members[names[0]] = Json{};
    rejects(in);
    in.members["edits"].members.erase(names[0]);
    rejects(in);
    in.members["edits"].members["lineEdit_20"] = stringValue("");
    rejects(in);
    const std::map<std::string, std::string> other{{"lineEdit_20", "8"}};
    rejects(inputs(), &other);
}

unsigned compareOriginalPanels(const char *path) {
    std::ifstream stream(path, std::ios::binary);
    assert(stream);
    const std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    const auto report = capture_json::Parser(text, 1024*1024, 65536).parse();
    const auto &initial = report.at("initial_register_bytes").items;
    unsigned compared = 0;
    for (const auto &c : report.at("panel_cases").items) for (const char *source : {"linux", "windows"}) {
        auto in = inputs();
        auto &device = in.members["device"];
        device.members["accepts_writes"] = c.at("accepts");
        for (unsigned i = 0; i < 3; ++i) {
            device.members["reads"].items[i].members["value"] = initial.at(i);
            in.members["edits"].members[names[i]] = c.at("edits").items.at(i);
        }
        in.members["source_build"] = stringValue(std::string(source) + "-1506");
        const auto result = run(in);
        const auto &expected = c.at(source);
        std::size_t i = 0;
        for (const auto &w : expected.at("register_bytes_requested").items) {
            const auto command = capture_json::uint(w.items.at(0), 3);
            const auto byte = capture_json::uint(w.items.at(1), 255);
            const auto &f = result.fields.at(i++);
            assert(command >= 1 && f.control == names[command-1]);
            assert(std::stoul(f.raw.substr(f.raw.find("]=0x") + 4), nullptr, 16) == byte);
            assert(f.display == (c.at("accepts").items.at(command-1).text == "true" ?
                                 "Accepted by simulation" : "Rejected by simulation"));
        }
        assert(result.fields.at(i).control == "pushButton" && result.fields.at(i).display == "Applied!");
        assert(result.fields.size() == i + 4);
        for (unsigned rail = 0; rail < 3; ++rail) {
            const auto &f = result.fields.at(i + 1 + rail);
            assert(f.raw == expected.at("readback_bytes").items.at(rail).text);
            assert(f.display == expected.at("display_values").items.at(rail).text);
        }
        ++compared;
    }
    assert(compared != 0);
    return compared;
}
}

int main(int argc, char **argv) {
    conversion();
    orderedWrites();
    editOverrides();
    polling();
    invalidCaptures();
    std::cout << "W790 rail Apply: " << positiveCases << " simulated captures passed, "
              << negativeCases << " invalid captures rejected\n";
    assert(argc <= 2);
    if (argc == 2) std::cout << compareOriginalPanels(argv[1]) << " original panel replays matched\n";
}
