// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_wrx90_a.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>

using namespace octool::core;
namespace {
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
const std::string firmware = R"("firmware":"MBEC-X690-0139")";

std::string hex(unsigned value, unsigned width) {
    std::ostringstream out;
    out << "0x" << std::uppercase << std::hex << std::setfill('0') << std::setw(static_cast<int>(width)) << value;
    return out.str();
}

std::string capture(const std::string &action, const std::string &body) {
    return R"({"schema":1,"board":"wrx90e","pci_vendor":4130,"dmi_product":"Pro WS WRX90E-SAGE SE","action":")" +
           action + R"(","inputs":{)" + firmware + "," + body + "}}";
}

std::string boot(unsigned mode, bool fallback = false, unsigned seed = 64) {
    std::string body = fallback ? R"("route":"boot-fallback")" : R"("route":"checked-entry")";
    std::string page0, page1;
    for (unsigned i = 0; i < 13; ++i) {
        auto &page = i < 8 ? page0 : page1;
        if (!page.empty()) page += ",";
        page += std::to_string((seed + i) % 256u);
    }
    body += R"(,"page0":[)" + page0 + R"(],"page1":[)" + page1 + "]";
    if (!fallback)
        body += R"(,"mode":)" + std::to_string(mode) +
                R"(,"active_word":369,"timer_before":{"tcon":160,"tmod":206,"ie":196,"sfr86":80,"counter":17767})";
    return capture("tmc-startup-1405", body);
}

std::string pending(unsigned phase, unsigned active, unsigned target, bool peer) {
    return capture("tmc-slot5-service-1405", R"("phase":)" + std::to_string(phase) +
                   R"(,"active_word":)" + std::to_string(active) + R"(,"queued_word":)" + std::to_string(target) +
                   R"(,"request_word":324,"slot4_pending":)" + (peer ? "true" : "false"));
}

std::string host(const std::string &edition, const std::string &edit, unsigned phase) {
    return capture("tmc-slot5-apply-1405", R"("original_os":")" + edition + R"(","lineEdit_17":")" +
                   edit + R"(","phase":)" + std::to_string(phase));
}

BoardPanelResult accepted(const std::string &text, const Edits *overrides = nullptr) {
    auto r = overrides ? simulateBoardPanelEdit(text, *overrides) : decodeBoardPanelCapture(text);
    if (r.error) throw std::runtime_error(r.detail);
    assert(r.panel == "tr5_mb2" && r.board == "wrx90e" && !r.fields.empty());
    return r;
}

const BoardPanelField &get(const BoardPanelResult &r, const std::string &id) {
    const auto it = std::find_if(r.fields.begin(), r.fields.end(),
                                 [&](const BoardPanelField &f) { return f.control == id; });
    if (it == r.fields.end()) throw std::runtime_error("Missing field " + id);
    return *it;
}

std::string replaced(std::string text, const std::string &old, const std::string &replacement) {
    const auto found = text.find(old);
    assert(found != std::string::npos);
    text.replace(found, old.size(), replacement);
    return text;
}

std::string readFile(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("Cannot open " + path);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

unsigned fixtureTests(const std::string &directory) {
    unsigned count = 0;
    for (const char *name : {"startup", "fallback", "service", "apply"}) {
        const auto path = directory + "/r7-wrx90-a-" + name + "-1405.json";
        const auto text = readFile(path);
        const auto r = accepted(text);
        const auto root = capture_json::Parser(text).parse();
        BoardPanelResult direct;
        direct.board = root.at("board").text;
        direct.action = root.at("action").text;
        direct.dmiProduct = root.at("dmi_product").text;
        direct.pciVendor = static_cast<std::uint16_t>(capture_json::uint(root.at("pci_vendor"), 65535));
        decodeR7Wrx90A(root.at("inputs"), direct);
        assert(direct.fields.size() == r.fields.size() && direct.detail == r.detail);
        for (std::size_t i = 0; i < r.fields.size(); ++i) {
            const auto &a = r.fields[i], &b = direct.fields[i];
            assert(a.control == b.control && a.label == b.label && a.raw == b.raw && a.display == b.display &&
                   a.visible == b.visible);
        }
        assert(direct.panelTextEdits.size() == r.panelTextEdits.size());
        if (std::string(name) == "startup") {
            assert(get(r, "tmc_gpio_0034").display == "0x98" && get(r, "tmc_gpio_0114").display == "0x52");
            assert(get(r, "tmc_timer_ie").display == "0x46");
        } else if (std::string(name) == "fallback") {
            assert(get(r, "tmc_gpio_0004").raw == "0x55" && get(r, "tmc_gpio_0004").display == "0x75");
        } else if (std::string(name) == "service") {
            assert(get(r, "tmc_service_writes").display == "0xFDF3=0x10 0x1052=0x01 0x1053=0x50");
        } else {
            assert(get(r, "tmc_readback").display == "0x0158" && r.panelTextEdits.at(0).control == "lineEdit_17");
        }
        ++count;
    }
    return count;
}

unsigned recordedChainTests(const std::string &validation) {
    const auto archive = capture_json::Parser(readFile(validation + "/r7-wrx90-a-rea.json")).parse();
    const auto &samples = archive.at("replay").at("host_to_firmware").items;
    for (const auto &row : samples) {
        const unsigned phase = capture_json::uint(row.at("phase"), 3);
        const auto r = accepted(host(phase == 1 ? "linux" : "windows", row.at("edit").text, phase));
        const auto &bytes = row.at("emitted_pair").items;
        assert(get(r, "tmc_host_high").display == hex(capture_json::uint(bytes.at(0), 255), 2));
        assert(get(r, "tmc_host_low").display == hex(capture_json::uint(bytes.at(1), 255), 2));
        assert(get(r, "tmc_readback").display == hex(capture_json::uint(row.at("readback"), 65535), 4));
        assert(get(r, "tmc_slot_active").display ==
               hex(capture_json::uint(row.at("active_after_one_service"), 65535), 4));
        const bool pendingBit = capture_json::equals(row.at("pending_after"), Json::Boolean, "true");
        assert(get(r, "tmc_pending_mask").display == (pendingBit ? "0x20" : "0x00"));
    }
    assert(samples.size() == 28);
    return static_cast<unsigned>(samples.size());
}

unsigned bootTests() {
    unsigned cases = 0;
    const unsigned values[] = {32, 0, 0, 0, 0, 0, 223, 0, 1, 0, 1, 0, 1};
    for (unsigned mode = 0; mode < 256; ++mode) {
        for (const bool fallback : {false, true}) {
            const auto r = accepted(boot(mode, fallback, mode));
            const unsigned group = mode & 127u;
            const bool tables = !fallback && group == 0;
            assert(get(r, "tmc_table0_writes").display == (tables ? "100" : "0"));
            assert(get(r, "tmc_table1_writes").display == (tables ? "56" : "0"));
            for (unsigned i = 0; i < 13; ++i) {
                const unsigned old = (mode + i) % 256u;
                unsigned expected = tables && i != 3 && i != 9 ? values[i] : old;
                if (fallback && i == 0) expected |= 32u;
                const unsigned address = i < 8 ? 4u + i * 16u : 260u + (i - 8u) * 16u;
                const std::string key = "tmc_gpio_" + hex(address, 4).substr(2);
                const auto &field = get(r, key);
                assert(field.raw == hex(old, 2) && field.display == hex(expected, 2));
            }
            if (fallback) {
                assert(get(r, "tmc_gpio_write_order").display == "0x0004");
                assert(get(r, "tmc_startup_stop").display == "0x03ED");
            } else {
                assert(get(r, "tmc_gpio_write_order").display == (tables ?
                       "0x0004 0x0044 0x0024 0x0054 0x0014 0x0064 0x0074 0x0104 0x0124 0x0134 0x0144" : "None"));
                assert(get(r, "tmc_startup_mode").display == hex(group == 1 ? 0u : mode, 2));
                assert(get(r, "tmc_startup_stop").display == (tables ? "0x9A42" : group == 1 ? "0x9ABD" : "0x9AC0"));
                assert(get(r, "tmc_timer_ie").display == (tables ? "0x46" : group == 1 ? "0xC6" : "0x44"));
                assert(get(r, "tmc_timer_counter").display == (group < 2 ? "0xF63B" : "0x4567"));
                assert(get(r, "tmc_slot_active").display == (tables ? "0x0150" : "0x0171"));
            }
            assert(r.panelTextEdits.empty());
            ++cases;
        }
    }
    return cases;
}

unsigned serviceTests() {
    struct Sample { unsigned active, target, next; };
    const Sample samples[] = {{337,288,329}, {337,328,329}, {336,328,328}, {335,328,328}, {328,328,328},
                              {328,335,335}, {328,336,336}, {328,337,336}, {328,511,336}};
    unsigned cases = 0;
    for (const auto &s : samples) for (const unsigned phase : {1u, 3u}) for (const bool peer : {false, true}) {
        const auto r = accepted(pending(phase, s.active, s.target, peer));
        const bool settled = s.next == s.target;
        const unsigned mask = (peer ? 16u : 0u) | (settled ? 0u : 32u);
        const std::string pair = "0x1052=0x01 0x1053=" + hex(s.next & 255u, 2);
        assert(get(r, "tmc_service_writes").display == (settled ? "0xFDF3=" + hex(mask, 2) + " " + pair : pair));
        assert(get(r, "tmc_slot_active").display == hex(s.next, 4) && get(r, "tmc_slot_target").display == hex(s.target, 4));
        assert(get(r, "tmc_request_word").display == "0x0144" && get(r, "tmc_pending_mask").display == hex(mask, 2));
        assert(get(r, "tmc_service_flags").display == (mask ? "0x91" : "0x81"));
        assert(get(r, "tmc_slot4_active").display == (peer ? "0x0148" : "0x0140"));
        assert(get(r, "tmc_irq_phase").display == std::to_string(phase) && get(r, "tmc_overflow_counts").display == "2501");
        assert(r.panelTextEdits.empty());
        ++cases;
    }
    return cases;
}

unsigned hostTests() {
    unsigned cases = 0;
    std::set<std::string> packed;
    for (const char *edition : {"linux", "windows"}) {
        for (unsigned n = 1800; n <= 3199; ++n) {
            const auto r = accepted(host(edition, std::to_string(n), n % 2 ? 3u : 1u));
            const unsigned raw = n * 4u / 25u;
            const unsigned next = std::max(328u, std::min(344u, raw));
            assert(get(r, "tmc_readback").display == hex(raw, 4));
            assert(get(r, "tmc_host_high").display == "0x01" && get(r, "tmc_host_low").display == hex(raw & 255u, 2));
            assert(get(r, "tmc_slot_active").display == hex(next, 4));
            assert(get(r, "tmc_pending_mask").display == (next == raw ? "0x00" : "0x20"));
            assert(get(r, "tmc_slot_target").display == hex(raw == 336 ? 0u : raw, 4));
            assert((get(r, "tmc_service_writes").display == "None") == (raw == 336));
            assert(r.panelTextEdits.size() == 1 && r.panelTextEdits.front().value == std::to_string(n));
            packed.insert(get(r, "tmc_readback").display);
            ++cases;
        }
    }
    assert(packed.size() == 224);
    return cases;
}

unsigned editTests() {
    const auto sample = host("linux", "2150", 1);
    const Edits edit{{"lineEdit_17", " +002400 "}};
    const auto a = accepted(sample, &edit);
    assert(a.panelTextEdits.front().value == " +002400 " && get(a, "lineEdit_17").display == "2400");
    assert(get(a, "tmc_readback").display == "0x0180" && get(a, "tmc_pending_mask").display == "0x20");
    assert(get(accepted(sample), "tmc_readback").display == "0x0158");
    return 2;
}

unsigned rejectedTests() {
    const auto h = host("linux", "2150", 1), b = boot(0), s = pending(1, 328, 336, true);
    const std::vector<std::string> malformed = {
        replaced(h, "MBEC-X690-0139", "MBEC-X690-0140"), replaced(h, "SAGE SE", "SAGE SE II"),
        replaced(h, "4130", "32902"), replaced(h, "wrx90e", "trx50"), replaced(h, "linux", "bsd"),
        replaced(h, R"("2150")", "2150"), replaced(h, R"("phase":1)", R"("phase":1,"extra":0)"),
        host("linux", "1799", 1), host("linux", "3200", 1), host("linux", "2400.0", 1),
        host("linux", "", 1), host("linux", "-2400", 1), host("linux", "2400", 0), host("linux", "2400", 2),
        replaced(b, "checked-entry", "selector-helper"), replaced(b, "checked-entry", "boot-fallback"),
        replaced(b, "64,65,66", "64,66"), replaced(b, "72,73,74", "72,73,74,75"),
        replaced(b, "64,65", "256,65"), replaced(b, "72,73", "-1,73"), replaced(b, R"("mode":0)", R"("mode":256)"),
        replaced(b, "17767", "65536"), replaced(b, "369", "287"), replaced(b, R"("sfr86":80)", R"("sfr86":true)"),
        pending(4,328,336,true), pending(0,328,336,true), pending(1,512,336,true), pending(1,328,287,true),
        replaced(s, "true", "1"), replaced(s, "324", "511.5"), replaced(s, "request_word", "unrecorded_word")
    };
    auto rejected = [](const BoardPanelResult &r) {
        assert(r.error == -EINVAL && !r.detail.empty() && r.fields.empty() && r.panelTextEdits.empty());
    };
    for (const auto &text : malformed) rejected(decodeBoardPanelCapture(text));
    rejected(simulateBoardPanelEdit(h, {{"other", "2400"}}));
    rejected(simulateBoardPanelEdit(h, {{"lineEdit_17", "1750"}}));
    rejected(simulateBoardPanelEdit(b, {{"lineEdit_17", "2150"}}));
    rejected(simulateBoardPanelEdit(s, {{"lineEdit_17", "2150"}}));
    return static_cast<unsigned>(malformed.size()) + 4u;
}

void compareOriginals(const char *file) {
    std::ifstream input(file);
    if (!input) throw std::runtime_error("Missing original comparison file");
    std::size_t cases = 0, fields = 0;
    std::string line;
    while (std::getline(input, line)) {
        const auto row = capture_json::Parser(line).parse();
        Edits overrides;
        if (row.has("edits")) {
            for (const auto &entry : row.at("edits").members) overrides.emplace(entry.first, entry.second.text);
        }
        const auto r = accepted(row.at("capture").text, row.has("edits") ? &overrides : nullptr);
        for (const char *column : {"display", "raw"}) {
            if (!row.has(column)) continue;
            for (const auto &expected : row.at(column).members) {
                const auto &field = get(r, expected.first);
                const auto &value = std::string(column) == "display" ? field.display : field.raw;
                if (value != expected.second.text)
                    throw std::runtime_error("Original row " + std::to_string(cases) + " " + expected.first + " " +
                                             column + " expected " + expected.second.text + ", got " + value);
                ++fields;
            }
        }
        ++cases;
    }
    assert(cases && fields);
    std::cout << "WRX90E original comparisons=" << cases << " field values=" << fields << '\n';
}
}

int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "--compare-file") {
        compareOriginals(argv[2]);
        return 0;
    }
    const std::string source = __FILE__;
    const auto project = source.substr(0, source.find_last_of("/\\") + 1) + "../../";
    const auto publicFixtures = fixtureTests(project + "analysis/fixtures");
    const auto archived = recordedChainTests(project + "docs/validation");
    const auto boots = bootTests(), services = serviceTests(), hosts = hostTests();
    const auto edits = editTests(), rejected = rejectedTests();
    std::cout << "WRX90E 1405 fixtures=" << publicFixtures << " direct fixture comparisons=" << publicFixtures
              << " archived chains=" << archived << " startup/fallback=" << boots
              << " pending service=" << services << " packed edits=" << hosts
              << " edit/reload=" << edits << " rejected=" << rejected
              << " public captures=" << publicFixtures + archived + boots + services + hosts + edits + rejected << '\n';
}
