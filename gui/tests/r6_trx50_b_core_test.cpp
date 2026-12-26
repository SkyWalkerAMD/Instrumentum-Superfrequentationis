// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace octool::core;
namespace {
const std::array<std::string, 8> controls{{"8", "9", "10", "11", "13", "14", "15", "18"}};
unsigned valid = 0, invalid = 0;
std::set<std::string> uniqueInputs;
struct Config {
    unsigned probes = 0;
    std::array<std::string, 8> edits{{"2", "3", "65537", "4294967295", "6", "1777", "8", "65538"}};
    std::string options, dmi = "Pro WS trx50-SAGE WIFI", source = "linux", modes = R"({"0":28,"1":27})";
    int bdf = 262;
    bool shimada = false;
    std::string json() const {
        std::ostringstream out;
        out << std::boolalpha << R"({"schema":1,"board":"tr5","pci_vendor":4130,"action":"fallback-vrm-apply","dmi_product":")"
            << dmi << R"(","inputs":{"source":")" << source << R"(","tr5_bdf":)" << bdf
            << R"(,"shimada":)" << shimada << R"(,"initial_page":1,"initial_ec_mode":165,"vout_modes":)" << modes
            << R"(,"probe_6c":)" << static_cast<bool>(probes & 1)
            << R"(,"probe_88":)" << static_cast<bool>(probes & 2)
            << R"(,"probe_a0":)" << static_cast<bool>(probes & 4) << R"(,"edits":{)";
        for (std::size_t i = 0; i < edits.size(); ++i)
            out << (i ? "," : "") << "\"lineEdit_" << controls[i] << "\":\"" << edits[i] << "\"";
        out << "}" << options << "}}";
        return out.str();
    }
};
const BoardPanelField *find(const BoardPanelResult &out, const std::string &id) {
    const auto it = std::find_if(out.fields.begin(), out.fields.end(),
                                 [&](const BoardPanelField &f) {return f.control == id;});
    return it == out.fields.end() ? nullptr : &*it;
}
const BoardPanelField &field(const BoardPanelResult &out, const std::string &id) {
    const auto *p = find(out, id);
    assert(p);
    return *p;
}
BoardPanelResult decode(const Config &config) {
    const auto json = config.json();
    assert(uniqueInputs.insert(json).second);
    auto out = decodeBoardPanelCapture(json);
    assert(out.error == 0 && out.panel == "tr5_mb");
    assert(out.panelTextEdits.size() == 8);
    ++valid;
    return out;
}
void reject(const Config &c) {
    const auto json = c.json();
    assert(uniqueInputs.insert(json).second);
    assert(decodeBoardPanelCapture(json).error != 0);
    ++invalid;
}
void combinations() {
    for (unsigned probes = 0; probes < 8; ++probes) {
        for (unsigned mask = 0; mask < 256; ++mask) {
            Config c;
            c.probes = probes;
            const bool sixC = (probes & 1u) != 0;
            unsigned operations = 4;
            for (std::size_t i = 0; i < controls.size(); ++i) {
                if ((mask & (1u << i)) == 0) c.edits[i].clear();
                else operations += sixC && (i == 1 || i == 3) ? 2u : 4u;
            }
            const auto out = decode(c);
            assert(field(out, "messageBox").display == "Applied!" && field(out, "refresh_dispatch").raw == "1");
            assert(field(out, "gate_order").raw == "lineEdit_8 lineEdit_9 lineEdit_10 lineEdit_11 lineEdit_13 lineEdit_14 lineEdit_15 lineEdit_18");
            assert(find(out, "transfer_" + std::to_string(operations - 1)));
            assert(!find(out, "transfer_" + std::to_string(operations)) && !find(out, "wait"));
            assert(field(out, "ec_mode").display == ((sixC ? (mask & ~10u) : mask) ? "2" : "165"));
            for (std::size_t i = 0; i < controls.size(); ++i) {
                const auto *source = find(out, "value_lineEdit_" + controls[i]);
                assert(static_cast<bool>(source) == !c.edits[i].empty());
                if (source) assert(source->raw == "lineEdit_" + controls[i == 6 && !sixC ? 4 : i]);
            }
            if (mask & 64u) {
                const std::string control = sixC ? "word_ec-smb_6c_0_28" : "word_ec-smb_a0_1_28";
                const auto &word = field(out, control);
                assert(word.raw == (sixC ? "0xc802" : (mask & 16u) ? "0xc835" : "0xc8e1"));
            }
            if (mask & 8u) {
                const std::string control = sixC ? "word_amd-smb_40_1_46" :
                                            (probes & 2u) ? "word_ec-smb_88_1_46" : "word_ec-smb_84_1_46";
                const auto &word = field(out, control);
                assert(word.raw == (sixC ? "0x0000" : "0xffff"));
            }
        }
    }
}
void partial() {
    for (const unsigned probes : {0u, 1u}) {
        const unsigned count = probes ? 32u : 36u;
        Config config;
        config.probes = probes;
        config.options = R"(,"initial_words":[{"bus":"ec-smb","address":108,"page":3,"command":70,"word":43690}])";
        const auto all = decode(config);
        assert(field(all, "word_ec-smb_6c_3_46").raw == "0xaaaa");
        for (unsigned n = 0; n < count; ++n) {
            config.options = ",\"wait_before\":" + std::to_string(n);
            const auto interrupted = decode(config);
            assert(!find(interrupted, "messageBox") && field(interrupted, "refresh_dispatch").raw == "0");
            const std::string transfer = "transfer_" + std::to_string(n);
            const auto &next = field(all, transfer);
            assert(field(interrupted, "wait").label == next.label && !find(interrupted, transfer));
            for (unsigned j = 0; j < n; ++j) {
                const auto key = "transfer_" + std::to_string(j);
                assert(field(interrupted, key).raw == field(all, key).raw);
                assert(field(interrupted, key).display == field(all, key).display);
            }
            if (n == 1 || n == 3) continue;
            config.options = ",\"refused\":[" + std::to_string(n) + "]";
            const auto refused = decode(config);
            assert(field(refused, "messageBox").display == "Applied!" && field(refused, "refresh_dispatch").raw == "1");
            assert(field(refused, "transfer_" + std::to_string(n)).display.find("Rejected") == 0);
        }
    }
    Config c;
    c.options = R"(,"refused":[0],"initial_words":[{"bus":"ec-smb","address":132,"page":1,"command":70,"word":455}],"wait_before":19)";
    const auto waiting = decode(c);
    assert(field(waiting, "transfer_1").raw == "0x80 0x20 0x001b");
    assert(field(waiting, "word_ec-smb_84_1_46").raw == "0xffff" && field(waiting, "ec_mode").display == "0");
    c.options = R"(,"refused":[18],"initial_words":[{"bus":"ec-smb","address":132,"page":1,"command":70,"word":455}])";
    assert(field(decode(c), "word_ec-smb_84_1_46").raw == "0x01c7");
    c.modes = "{}";
    assert(field(decode(c), "wait").label == "local88 ec-smb read");
    c.modes = R"({"0":28,"2":77})";
    c.options = R"(,"initial_pages":[{"bus":"ec-smb","address":128,"page":2},{"bus":"ec-smb","address":160,"page":3}],"refused":[0,21])";
    const auto separate = decode(c);
    assert(field(separate, "transfer_1").raw == "0x80 0x20 0x004d");
    assert(field(separate, "word_ec-smb_a0_3_28").raw == "0xc835");
}
void inputs() {
    Config c;
    assert(uniqueInputs.insert(c.json() + "\nlineEdit_13=2,lineEdit_15=bad").second);
    const auto change = simulateBoardPanelEdit(c.json(), {{"lineEdit_13", "2"}, {"lineEdit_15", "bad"}});
    assert(change.error == 0 && field(change, "word_ec-smb_a0_1_28").raw == "0xc8c3");
    ++valid;
    assert(uniqueInputs.insert(c.json() + "\nlineEdit_12=6").second);
    assert(simulateBoardPanelEdit(c.json(), {{"lineEdit_12", "6"}}).error != 0); ++invalid;
    for (auto name : {"Pro WS TRX50-SAGE WIFI", "Pro WS WRX90E-SAGE SE", "WRX90E TRX50"}) {
        c.dmi = name;
        reject(c);
    }
    c.dmi = "Pro WS wrx90e-SAGE SE";
    c.bdf = -1;
    reject(c);
    c.shimada = true;
    assert(field(decode(c), "messageBox").display == "Applied!");
    c.source = "windows";
    reject(c);
    c.source = "linux";
    for (const char *opt : {R"(,"refused":[3])", R"(,"refused":[8,8])", R"(,"refused":[36])",
                           R"(,"wait_before":-1)", R"(,"wait_before":36)",
                           R"(,"initial_words":[{"bus":"amd-smb","address":136,"page":0,"command":40,"word":0}])"}) {
        c.options = opt;
        reject(c);
    }
    c.options.clear();
    c.modes = R"({"01":28})";
    reject(c);
    c.modes = R"({"0":256})";
    reject(c);
    c.modes = R"({"0":28})";
    c.options = R"(,"initial_pages":[{"bus":"ec-smb","address":160,"page":3},{"bus":"ec-smb","address":160,"page":0}])";
    reject(c);
    c.options = R"(,"initial_pages":[{"bus":"ec-smb","address":192,"page":3}])";
    reject(c);
}

std::string bytes(const std::vector<unsigned> &v) {
    std::string s = "[";
    for (std::size_t i = 0; i < v.size(); ++i) s += (i ? "," : "") + std::to_string(v[i]);
    return s + "]";
}

Config amdCapture(std::size_t index, const std::string &op, const std::vector<unsigned> &busy,
                  const std::vector<unsigned> &done, const std::string &extra = "") {
    Config c;
    c.probes = 1;
    c.edits.fill("");
    c.edits[index] = index == 1 ? "7" : "70000";
    c.options = ",\"amd_status\":{\"lineEdit_" + controls[index] + "\":{\"" + op +
        "\":{\"busy_raw\":" + bytes(busy) + ",\"done_raw\":" + bytes(done) + extra + "}}}";
    return c;
}

void amdPolling() {
    for (const std::size_t index : {1u, 3u}) for (const char *op : {"page", "word"}) {
        const auto prefix = "amd_lineEdit_" + controls[index] + "_" + op + "_";
        for (unsigned n = 0; n <= 20; ++n) {
            std::vector<unsigned> busy(n, 0x81), done(n, 0xe8);
            busy.push_back(0xfe);
            done.push_back(0x83);
            if (n < 20) done.push_back(0x02);
            const auto out = decode(amdCapture(index, op, busy, done));
            assert(field(out, prefix + "state").raw == "ready");
            assert(field(out, prefix + "busy_reads").raw == std::to_string(n + 1));
            assert(field(out, prefix + "done_reads").raw == std::to_string(n + (n == 20 ? 1 : 2)));
            assert(field(out, prefix + "busy_delays").raw == std::to_string(n));
            assert(field(out, prefix + "done_delays").raw == std::to_string(n));
            assert(field(out, prefix + "launches").raw == "1" && find(out, "messageBox"));
        }
        for (unsigned repeats = 0; repeats <= 25; ++repeats) {
            std::vector<unsigned> busy(repeats + 1, 0), done;
            for (unsigned i = 0; i <= repeats; ++i) {
                done.push_back(2);
                done.push_back(i == repeats ? 0x82 : 8);
            }
            const auto out = decode(amdCapture(index, op, busy, done, ",\"refused_launches\":[0]"));
            assert(field(out, prefix + "state").raw == "ready");
            assert(field(out, prefix + "launches").raw == std::to_string(repeats + 1));
            assert(field(out, prefix + "done_delays").raw == "0" && find(out, "messageBox"));
            assert(field(out, prefix + "launch_0").display.find("Rejected") == 0);
            if (repeats) assert(field(out, prefix + "launch_" + std::to_string(repeats)).display.find("Accepted") == 0);
        }
        const auto before = decode(amdCapture(index, op, {}, {}));
        assert(field(before, prefix + "state").raw == "pending-busy" && !find(before, "messageBox"));
        assert(!find(before, prefix + "launch_0"));
        const auto submitted = decode(amdCapture(index, op, {0}, {}));
        assert(field(submitted, prefix + "state").raw == "pending-done" && find(submitted, prefix + "launch_0"));
        assert(!find(submitted, "messageBox"));
        if (std::string(op) == "word")
            assert(field(submitted, index == 1 ? "word_amd-smb_40_1_28" : "word_amd-smb_40_1_46").raw ==
                   (index == 1 ? "0xc813" : "0x1170"));
        const auto recheck = decode(amdCapture(index, op, {0}, {2}));
        assert(field(recheck, prefix + "state").raw == "pending-recheck" && !find(recheck, "messageBox"));
        const auto reissue = decode(amdCapture(index, op, {0}, {2, 0}));
        assert(field(reissue, prefix + "state").raw == "pending-busy" && field(reissue, prefix + "launches").raw == "1");
        std::vector<unsigned> busy(20, 1), done(19, 0);
        busy.push_back(1);
        busy.push_back(1);
        done.insert(done.end(), {2, 0, 0, 0});
        const auto exhausted = decode(amdCapture(index, op, busy, done));
        assert(field(exhausted, prefix + "launches").raw == "2");
        assert(field(exhausted, prefix + "busy_reads").raw == "22");
        assert(field(exhausted, prefix + "busy_delays").raw == "20");
        assert(field(exhausted, prefix + "done_delays").raw == "20");
        assert(field(exhausted, prefix + "state").raw == "timeout" && find(exhausted, "messageBox"));
    }
    auto bad = amdCapture(3, "word", {0}, {2, 2});
    bad.probes = 0;
    reject(bad);
    reject(amdCapture(0, "word", {0}, {2, 2}));
    reject(amdCapture(1, "read", {0}, {2, 2}));
    reject(amdCapture(1, "page", {256}, {2, 2}));
    reject(amdCapture(3, "word", {0}, {256}));
    reject(amdCapture(3, "word", {0}, {2, 2}, ",\"refused_launches\":[0,0]"));
    reject(amdCapture(3, "word", {0}, {2, 2}, ",\"untested_mode\":1"));
}
}

int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "--capture-lines") {
        std::ifstream input(argv[2]);
        if (!input) return 1;
        std::string line;
        while (std::getline(input, line)) {
            const auto out = decodeBoardPanelCapture(line);
            std::cout << "BEGIN\t" << out.error << '\t' << out.panel << '\n';
            for (const auto &field : out.fields)
                std::cout << field.control << '\t' << field.label << '\t' << field.raw << '\t' << field.display << '\n';
            std::cout << "END\n";
        }
        return input.bad() ? 1 : 0;
    }
    if (argc != 1) return 1;
    combinations();
    partial();
    inputs();
    amdPolling();
    assert(uniqueInputs.size() == valid + invalid);
    std::cout << valid << " valid inputs and " << invalid << " expected rejections\n";
    return 0;
}
