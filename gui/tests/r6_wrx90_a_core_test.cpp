// SPDX-License-Identifier: GPL-2.0-only
#include "../core/board_panel.h"
#include "../core/bounded_json.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>

namespace {
using octool::core::BoardPanelResult;
using octool::core::BoardPanelField;
using octool::core::decodeBoardPanelCapture;

std::string hex(unsigned value, unsigned width) {
    std::ostringstream out;
    out << "0x" << std::setfill('0') << std::setw(static_cast<int>(width)) << std::uppercase << std::hex << value;
    return out.str();
}

std::string capture(const std::string &profile, const std::string &extra = "") {
    return R"({"schema":1,"board":"wrx90e","pci_vendor":4130,"dmi_product":"Pro WS WRX90E-SAGE SE",)"
           R"("action":"first-apply","inputs":{"ec_selector0":[1,2,1,0,7],)"
           R"("enable_ec":{"58":49,"5c":255,"59":68,"5d":160},"ec_tmc":[165,90],"edits":{},)"
           R"("checked":false,"tmc_grid_read":true,"tmc_peripherals_1405":)" + profile + extra + "}}";
}

const std::string &shown(const BoardPanelResult &r, const std::string &key) {
    assert(!r.error);
    const auto control = "tmc_peripherals_1405." + key;
    const auto row = std::find_if(r.fields.begin(), r.fields.end(), [&](const BoardPanelField &f) {
        return f.control == control;
    });
    assert(row != r.fields.end());
    return row->display;
}

void rejected(const std::string &text) {
    const auto r = decodeBoardPanelCapture(text);
    assert(r.error == -EINVAL && r.fields.empty() && !r.tmcState.available);
}

const std::string timer = R"("tcon":183,"tmod":167,"ie":131,"sfr86":128,"counter":63998)";
const std::string slot = R"("cache_word":51966,"lower_word":288,"upper_word":511,"active_word":336,)"
                         R"("queued_word":437,"pending_mask":1,"service_flags":129)";

unsigned startupTests() {
    for (unsigned mode = 0; mode < 256; ++mode) {
        const unsigned selector = mode & 0x7fu;
        const auto record = R"({"startup":{)" + timer + R"(,"mode":)" + std::to_string(mode) +
                            R"(,"active_word":369,"gpio_group":[1,18,35,52,69,86,103,120]}})";
        const auto r = decodeBoardPanelCapture(capture(record));
        assert(shown(r, "startup_mode_after") == hex(selector == 1 ? 0 : mode, 2));
        assert(shown(r, "startup_slot") == (selector == 0 ? "Called" : "Skipped"));
        assert(shown(r, "startup_timer") == (selector < 2 ? "Called" : "Skipped"));
        assert(shown(r, "counter") == (selector < 2 ? "0xF63B" : "0xF9FE"));
        assert(shown(r, "tcon") == (selector < 2 ? "0x97" : "0xB7"));
        assert(shown(r, "tmod") == (selector < 2 ? "0xA1" : "0xA7"));
        assert(shown(r, "ie") == (selector < 2 ? "0x83" : "0x03"));
        assert(shown(r, "sfr86") == "0x82");
        assert(shown(r, "startup_active") == (selector == 0 ? "0x0150" : "0x0171"));
        assert(shown(r, "startup_request") == (selector == 0 ? "0x0150" : "0xA55A"));
        const unsigned gpio[] = {32, 0, 0, 52, 0, 0, 223, 0};
        for (unsigned i = 0; i != 8; ++i) {
            assert(shown(r, "gpio_" + hex(16u * i + 4u, 2).substr(2)) == hex(selector == 0 ? gpio[i] : 1 + i * 17, 2));
        }
    }
    const auto same = decodeBoardPanelCapture(capture(R"({"startup":{)" + timer + R"(,"mode":0,"active_word":336}})"));
    assert(shown(same, "startup_request") == "0xA55A");
    return 257;
}

unsigned timerTests() {
    unsigned total = 0;
    for (const unsigned counts : {0u, 1u, 2u, 255u, 256u, 257u, 2501u, 32768u, 65534u, 65535u}) {
        for (int sample : {-1, 0, 1, 32768, 65535}) {
            const std::string value = sample < 0 ? "null" : std::to_string(sample);
            const auto record = R"({"timer_borrow":{)" + timer + R"(,"counts":)" + std::to_string(counts) +
                                R"(,"overflow_counter":)" + value + "}}";
            const auto r = decodeBoardPanelCapture(capture(record));
            const auto preload = (0x10000u - counts) & 0xffffu;
            assert(shown(r, "timer_poll") == (sample < 0 ? "Awaiting TF0" : "Returned"));
            assert(shown(r, "preload") == hex(preload, 4));
            assert(shown(r, "increments") == std::to_string(counts == 0 ? 65536u : counts));
            assert(shown(r, "counter") == hex(sample < 0 ? preload : static_cast<unsigned>(sample), 4));
            assert(shown(r, "ie") == (sample < 0 ? "0x81" : "0x83"));
            assert(shown(r, "tcon") == (sample < 0 ? "0x97" : "0xB7"));
            assert(shown(r, "tmod") == (sample < 0 ? "0xA1" : "0xA7"));
            assert(shown(r, "sfr86") == "0x82");
            ++total;
        }
    }
    return total;
}

unsigned gpioTests() {
    unsigned total = 0;
    for (unsigned seed : {0u, 1u, 31u, 32u, 127u, 128u, 223u, 224u, 254u, 255u}) {
        for (bool runtime : {false, true}) {
            std::string group;
            for (unsigned i = 0; i < 8; ++i) {
                if (i) group += ",";
                group += std::to_string((seed + 17u * i) & 255u);
            }
            const auto record = std::string(R"({"gpio_init":{"route":")") + (runtime ? "runtime" : "fallback") +
                                R"(","gpio_group":[)" + group + "]}}";
            const auto r = decodeBoardPanelCapture(capture(record));
            assert(shown(r, "gpio_04") == hex(runtime ? 32u : seed | 32u, 2));
            assert(shown(r, "gpio_34") == hex((seed + 51u) & 255u, 2));
            assert(shown(r, "gpio_64") == hex(runtime ? 223u : (seed + 102u) & 255u, 2));
            ++total;
        }
    }
    return total;
}

std::string direct(unsigned index, unsigned raw, const std::string &reply = "") {
    return R"({"indexed_request":{)" + slot + R"(,"index":)" + std::to_string(index) +
           R"(,"raw":)" + std::to_string(raw) + reply + "}}";
}

unsigned directTests() {
    unsigned total = 0;
    for (unsigned index : {0u, 35u, 36u, 37u, 164u, 255u}) {
        for (unsigned raw : {0u, 287u, 288u, 335u, 336u, 337u, 511u, 512u, 65535u}) {
            const auto limit = index < 36 ? 3u : 1u;
            for (unsigned callback = 0; callback < limit; ++callback) {
                const auto r = decodeBoardPanelCapture(capture(direct(index, raw, index < 36
                                              ? R"(,"table_return":)" + std::to_string(callback) : "")));
                const bool accepted = index == 36 && raw >= 288 && raw <= 511 && raw != 336;
                const unsigned status = index == 36 ? 1u : index < 36 ? callback : 0u;
                assert(shown(r, "active_word") == "0x0150" && shown(r, "index_status") == hex(status, 2));
                assert(shown(r, "index_cache") == hex(status == 1 ? raw : 0xcafeu, 4));
                assert(shown(r, "queued_word") == hex(accepted ? raw : 437u, 4));
                assert(shown(r, "request_word") == hex(accepted ? raw : 0xa55au, 4));
                assert(shown(r, "index_calls") == (index == 36 ? "1" : "0"));
                assert(shown(r, "pending_mask") == (accepted ? "0x21" : "0x01"));
                assert(shown(r, "service_flags") == (accepted ? "0x91" : "0x81"));
                ++total;
            }
        }
    }
    const auto peer = decodeBoardPanelCapture(capture(direct(35, 335, R"(,"peer_device_flags":64)")));
    assert(shown(peer, "index_status") == "0x00" && shown(peer, "index_cache") == "0xCAFE");
    return total + 1;
}

std::string host(const std::string &writes, unsigned index = 36, const std::string &extra = "") {
    return R"({"host_writes":{)" + slot + R"(,"index":)" + std::to_string(index) +
           R"(,"writes":[)" + writes + "]" + extra + "}}";
}

unsigned hostTests() {
    const std::string hi = R"({"offset":83,"byte":1})", lo = R"({"offset":84,"byte":81})";
    const std::string invalid = R"({"offset":80,"byte":164})";
    const auto empty = decodeBoardPanelCapture(capture(host("")));
    assert(shown(empty, "index_status") == "Unobserved" && shown(empty, "index_cache") == "0xCAFE");
    const auto select = decodeBoardPanelCapture(capture(host(invalid, 36, R"(,"fb67":166)")));
    assert(shown(select, "index_status") == "0xA6" && shown(select, "index") == "0x24");
    const auto high = decodeBoardPanelCapture(capture(host(hi)));
    assert(shown(high, "index_cache") == "0x01FE" && shown(high, "index_calls") == "0");
    const auto shortLow = decodeBoardPanelCapture(capture(host(lo)));
    assert(shown(shortLow, "index_cache") == "0xCA51" && shown(shortLow, "index_status") == "0x01");
    assert(shown(shortLow, "index_decision") == "Outside raw bounds");
    const auto both = decodeBoardPanelCapture(capture(host(hi + "," + invalid + "," + lo)));
    assert(shown(both, "queued_word") == "0x0151" && both.tmcState.gridLowText == "0x51");
    const auto grid = decodeBoardPanelCapture(capture(host(hi + "," + lo), R"(,"tmc_grid_bytes":[222,173])"));
    assert(grid.tmcState.storedWord == 337 && grid.tmcState.gridHighText == "0xDE" && grid.tmcState.gridLowText == "0xAD");
    const auto alias = decodeBoardPanelCapture(capture(host(hi + "," + lo, 164)));
    assert(shown(alias, "index_status") == "0x00" && shown(alias, "index_cache") == "0x0151");
    assert(shown(alias, "request_word") == "0xA55A");
    const auto switches = decodeBoardPanelCapture(capture(host(
        hi + R"(,{"offset":80,"byte":35},{"offset":84,"byte":205,"table_return":0},{"offset":80,"byte":36},)" + lo,
        36, R"(,"cache_words":[{"index":35,"word":4660}])")));
    assert(shown(switches, "index_cache") == "0x0151" && shown(switches, "queue_writes") == "1");
    return 8;
}

std::string scheduled(unsigned flags, unsigned dirty, unsigned other, unsigned raw, const std::string &extra = "") {
    return R"({"scheduled_index24":{)" + slot + R"(,"schedule_flags":)" + std::to_string(flags) +
           R"(,"dirty_slot_byte":)" + std::to_string(dirty) + R"(,"dirty_peer_byte":)" + std::to_string(other) +
           R"(,"raw":)" + std::to_string(raw) + extra + "}}";
}

unsigned scheduledTests() {
    unsigned total = 0;
    for (unsigned flags : {0u, 127u, 128u, 255u}) {
        for (unsigned dirty : {0u, 1u, 15u, 16u, 31u, 240u, 255u}) {
            for (unsigned raw : {287u, 336u, 420u}) {
                const auto r = decodeBoardPanelCapture(capture(scheduled(flags, dirty, 16, raw, R"(,"peer_device_flags":64)")));
                const bool scan = flags >= 128;
                const bool called = scan && (dirty & 16u);
                assert(shown(r, "schedule_flags") == hex(flags & 127u, 2));
                assert(shown(r, "dirty_slot_byte") == hex(scan ? (dirty & 224u) : dirty, 2));
                assert(shown(r, "dirty_peer_byte") == "0x10");
                assert(shown(r, "index_calls") == (called ? "1" : "0"));
                assert(shown(r, "index_cache") == hex(called ? raw : 0xcafeu, 4));
                assert(shown(r, "queued_word") == hex(called && raw == 420 ? raw : 437u, 4));
                ++total;
            }
        }
    }
    return total;
}

unsigned invalidTests() {
    const std::string malformed[] = {
        "null", "[]", "{}", R"({"bad":{}})", R"({"startup":{},"timer_borrow":{}})",
        R"({"startup":{)" + timer + R"(,"mode":256}})", R"({"startup":{)" + timer + R"(,"mode":0,"gpio_group":[]}})",
        R"({"startup":{)" + timer + R"(,"mode":1,"gpio_group":[0,0,0,0,0,0,0,256]}})",
        R"({"gpio_init":{"route":"runtime","gpio_group":[]}})", R"({"gpio_init":{"route":"other","gpio_group":[]}})",
        R"({"timer_borrow":{)" + timer + R"(,"counts":65536,"overflow_counter":null}})",
        R"({"timer_borrow":{)" + timer + R"(,"counts":1,"overflow_counter":false}})",
        direct(36, 65536), direct(35, 16), direct(36, 16, R"(,"table_return":0)"),
        direct(35, 16, R"(,"table_return":1,"peer_device_flags":64)"), direct(35, 16, R"(,"peer_device_flags":0)"),
        host(R"({"offset":80,"byte":34})"), host(R"({"offset":83,"byte":256})"),
        host(R"({"offset":82,"byte":0})"), host(R"({"offset":83,"byte":1,"table_return":1})"),
        host("", 36, R"(,"cache_words":[{"index":164,"word":1}])"),
        scheduled(128, 1, 0, 336), scheduled(128, 16, 256, 336)
    };
    for (const auto &text : malformed) rejected(capture(text));
    const auto ok = capture(direct(36, 336));
    auto wrongModel = ok;
    wrongModel.replace(wrongModel.find("Pro WS WRX90E-SAGE SE"), 21, "Pro WS WRX90E-SAGE SE Rev 2");
    rejected(wrongModel);
    auto trx = ok;
    trx.replace(trx.find("wrx90e"), 6, "trx50");
    trx.replace(trx.find("WRX90E-SAGE SE"), 14, "TRX50-SAGE WIFI");
    rejected(trx);
    auto vendor = ok;
    vendor.replace(vendor.find("4130"), 4, "32902");
    rejected(vendor);
    auto noTmc = ok;
    const std::string ec = R"("ec_tmc":[165,90],)";
    noTmc.erase(noTmc.find(ec), ec.size());
    rejected(noTmc);
    return static_cast<unsigned>(sizeof(malformed) / sizeof(malformed[0])) + 4;
}

int compareStream() {
    namespace cj = octool::core::capture_json;
    std::string line;
    unsigned cases = 0;
    while (std::getline(std::cin, line)) {
        const auto item = cj::Parser(line, 4u * octool::core::BoardPanelCaptureMaxBytes).parse();
        const auto r = decodeBoardPanelCapture(item.at("capture").text);
        if (r.error) {
            std::cerr << "Original comparison " << cases << ": " << r.detail << '\n';
            return 1;
        }
        for (const auto &expected : item.at("fields").members) {
            if (shown(r, expected.first) != expected.second.text) {
                std::cerr << "Original comparison " << cases << ", " << expected.first << ": "
                          << shown(r, expected.first) << " != " << expected.second.text << '\n';
                return 1;
            }
        }
        ++cases;
    }
    std::cout << "WRX90E original comparisons " << cases << '\n';
    return cases ? 0 : 1;
}
}

int main(int argc, char **argv) {
    if (argc == 2 && std::string(argv[1]) == "--compare-stream") return compareStream();
    const auto startup = startupTests(), timerCount = timerTests(), directCount = directTests(), gpioCount = gpioTests();
    const auto hostCount = hostTests(), scheduledCount = scheduledTests(), invalidCount = invalidTests();
    std::cout << "WRX90E 1405 simulated captures: startup=" << startup << " timer=" << timerCount
              << " gpio=" << gpioCount << " index=" << directCount << " host=" << hostCount << " scheduled=" << scheduledCount
              << " rejected=" << invalidCount << " total="
              << startup + timerCount + gpioCount + directCount + hostCount + scheduledCount + invalidCount << '\n';
}
