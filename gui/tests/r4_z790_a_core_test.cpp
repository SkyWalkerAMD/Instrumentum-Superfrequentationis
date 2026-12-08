// SPDX-License-Identifier: GPL-2.0-only
#include "r4_z790_a.h"
#include <cassert>
#include <cerrno>
#include <iostream>

using namespace octool::core;
namespace {
using Observations = std::vector<std::string>;
const Observations raw = {
    "\"raw\":\"0x00001900\"", "\"raw\":\"0x00b00000\"", "\"raw\":\"0x80000000\"", "\"raw\":\"0x39000000\""
};
const char *const names[] = {"tRPab_ext", "tPPD", "trefsbrd_A0", "trefsbrd"};
const unsigned values[] = {25, 11, 64, 57};
unsigned cases = 0;

std::string capture(const Observations &observations, unsigned mask = 1, std::string extra = "") {
    std::string json = "{\"format\":\"octool-intel-adl-mmio-rows-v1\",\"cpu\":\"intel-06_b7\",\"host_bridge\":\"8086:a700\",\"rtl\":[";
    for (unsigned i = 0; i < 4; ++i) {
        if (i) json += ',';
        json += mask & (1u << i) ? "\"0x1919191919191900\"" : "\"0xff19ff19ff19ff19\"";
    }
    json += "],\"mmio_reads\":[";
    for (unsigned i = 0; i < observations.size(); ++i) {
        if (i) json += ',';
        const auto offset = (mask & 3 ? 0xe000u : 0x1e000u) + (i < 2 ? 0u : 8u);
        json += "{\"field\":\"" + std::string(names[i]) + "\",\"offset\":" + adl_mmio::hex(offset,8) + ',' + observations[i] + '}';
    }
    return json + ']' + extra + '}';
}

IntelMemorySnapshot accepted(const std::string &input) {
    auto s = parseIntelMemoryCapture(input);
    assert(!s.error && s.valid && s.offline && s.adlMmioGroup && !s.adlMailbox);
    const auto canonical = intelMemoryJson(s);
    const auto imported = parseIntelMemoryCapture(canonical);
    assert(imported.valid && canonical == intelMemoryJson(imported));
    ++cases;
    return s;
}

void reject(const std::string &input) {
    auto s = parseIntelMemoryCapture(input);
    assert(s.error && !s.valid);
    ++cases;
}

capture_json::Json output(const IntelMemorySnapshot &s) {
    const auto canonical = intelMemoryJson(s);
    return capture_json::Parser(canonical).parse();
}

void faultsAtEachPosition() {
    for (unsigned row = 0; row < 4; ++row) {
        auto entries = raw;
        entries[row] = "\"mapping_failed\":true";
        auto s = accepted(capture(entries,1,",\"set_text_observed\":true"));
        assert(s.adlResults[row].hasReply && s.values[row].error == -EIO && !s.values[row].encoded);
        auto field = output(s).at("fields").items[row];
        assert(field.at("display").text == "0" && field.at("status").text == "null_mapping_streams_zero");
        entries[row] = "\"raw\":\"0x00000000\"";
        s = accepted(capture(entries));
        assert(s.values[row].error == 0 && !s.values[row].encoded);
        entries[row] = "\"kmod_result\":{\"request_status\":\"error\",\"completion_reads\":[\"0x0000000000000001\"],\"returned_word\":\"0x12345678ffffffff\"}";
        s = accepted(capture(entries));
        assert(s.values[row].error == -EIO && s.adlResults[row].lastReply == UINT32_MAX);
        assert(std::string(adl_mmio::rowStatus(s,row)) == "request_error_with_value");
        assert(s.values[row].encoded == (1u << (adl_mmio::fields()[row].high-adl_mmio::fields()[row].low+1)) - 1);
        entries[row] = "\"kmod_result\":{\"completion_reads\":[\"0x0000000000000001\"]}";
        s = accepted(capture(entries,1,",\"set_text_observed\":true"));
        assert(!s.adlResults[row].hasReply && s.values[row].error == -ENODATA);
        assert(std::string(adl_mmio::rowStatus(s,row)) == "completed_value_unknown");
        if (row + 1 < 4) assert(s.adlResults[row+1].hasReply && s.values[row+1].encoded == values[row+1]);
        entries[row] = "\"read_error\":true";
        s = accepted(capture(entries));
        assert(!s.adlResults[row].hasReply && s.values[row].error == -EIO);
        assert(output(s).at("fields").items[row].at("buffered").kind == capture_json::Json::Null);
        entries[row] = "\"mapping_unobserved\":true";
        s = accepted(capture(entries));
        assert(!s.adlResults[row].hasReply && s.values[row].error == -ENODATA);
        assert(std::string(adl_mmio::rowStatus(s,row)) == "mapping_unobserved");
        entries.resize(row+1);
        entries[row] = "\"kmod_result\":{\"completion_reads\":[\"0x0000000000000000\",\"0x0000000100000001\"],\"returned_word\":\"0xffffffffffffffff\"}";
        s = accepted(capture(entries,1,",\"capture_timeout\":true"));
        assert(!s.adlResults[row].hasReply && s.values[row].error == -EAGAIN);
        assert(std::string(adl_mmio::rowStatus(s,row)) == "capture_timeout");
        auto result = output(s);
        for (unsigned i = 0; i < 4; ++i) {
            assert(result.at("fields").items[i].at("display").kind == capture_json::Json::Null);
            if (i < row) assert(s.values[i].encoded == values[i]);
            if (i > row) assert(std::string(adl_mmio::rowStatus(s,i)) == "not_reached_in_trace");
        }
        s = accepted(capture(entries));
        assert(std::string(adl_mmio::rowStatus(s,row)) == "poll_pending");
        reject(capture(entries,1,",\"set_text_observed\":true"));
        if (row + 1 < 4) { entries.push_back(raw[row+1]); reject(capture(entries)); }
    }
}

void routingAndPublication() {
    for (unsigned mask = 0; mask < 16; ++mask) {
        auto s = accepted(capture(raw,mask));
        assert(s.adlPresenceMask == mask && s.adlTppdOffset == (mask & 3 ? 0xe000u : 0x1e000u));
        const auto result = output(s);
        for (unsigned i = 0; i < 4; ++i) {
            assert(!s.values[i].error && s.values[i].encoded == values[i]);
            const auto &field = result.at("fields").items[i];
            assert(field.at("name").text == names[i] && field.at("buffered").text == std::to_string(values[i]));
            assert(field.at("display").kind == capture_json::Json::Null);
        }
    }
    const auto published = output(accepted(capture(raw,3,",\"set_text_observed\":true")));
    for (unsigned i = 0; i < 4; ++i)
        assert(published.at("fields").items[i].at("display").text == std::to_string(values[i]));
    accepted(capture({}));
    reject(capture({},0,",\"set_text_observed\":true"));
    reject(capture(raw,1,",\"capture_timeout\":true"));
    auto invalid = capture(raw);
    invalid.replace(invalid.find("tRPab_ext"),9,"tPPD");
    reject(invalid);
    invalid = capture(raw);
    invalid.replace(invalid.find("0x0000e008"),10,"0x0001e008");
    reject(invalid);
    invalid = capture(raw);
    invalid.replace(invalid.find("intel-06_b7"),11,"intel-06_8f");
    reject(invalid);
}
}

int main() {
    routingAndPublication();
    faultsAtEachPosition();
    std::cout << "Z790 MMIO group cases passed: " << cases << '\n';
    return 0;
}
