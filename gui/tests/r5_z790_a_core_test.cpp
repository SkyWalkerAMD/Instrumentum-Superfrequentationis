// SPDX-License-Identifier: GPL-2.0-only
#include "r5_z790_a.h"
#include <cassert>
#include <cerrno>
#include <iostream>

using namespace octool::core;
namespace {
using Words = std::vector<std::string>;
using capture_json::Json;
const unsigned offsets[]{0xe0bc,0xe0bc,0xe088,0xe050,0xe050};
const unsigned lows[]{1,5,19,14,7};
const unsigned highs[]{4,7,21,20,13};
const char *const names[]{"reset_on_command","reset_delay","tCAL","tXPDLL","tXP"};
const unsigned expected[]{5,2,2,98,31};
const unsigned sample[]{0xffffffeb,0xffffff5f,0xffd7ffff,0xffd8bfff,0xffffcfff};
const std::string publish = ",\"set_text_observed\":true";
const std::string timedOut = ",\"capture_timeout\":true";
unsigned cases = 0;

std::string raw(unsigned value) { return "\"raw\":" + adl_mmio::hex(value,8); }
Words sampleReads() {
    Words reads;
    for (const auto v : sample) reads.push_back(raw(v));
    return reads;
}
std::string rtl(unsigned mask) {
    std::string json = "[";
    for (unsigned i = 0; i < 4; ++i) {
        if (i) json += ',';
        json += mask & (1u << i) ? "\"0x1919191919191900\"" : "\"0xffffffffffffffff\"";
    }
    return json + ']';
}
std::string capture(const Words &reads, unsigned mask, const std::string &extra = {}) {
    std::string json = "{\"format\":\"octool-intel-adl-reset-rows-v1\",\"cpu\":\"intel-06_b7\","
                       "\"host_bridge\":\"8086:a700\",\"rtl\":" + rtl(mask) + ",\"mmio_reads\":[";
    for (std::size_t i = 0; i < reads.size(); ++i) {
        if (i) json += ',';
        json += "{\"field\":\"" + std::string(names[i]) + "\",\"offset\":" +
                adl_mmio::hex((mask & 3 ? 0u : 0x10000u) + offsets[i],8) + ',' + reads[i] + '}';
    }
    return json + ']' + extra + '}';
}
std::string kmod(const std::vector<std::uint64_t> &states, const std::string &extra = {}) {
    std::string json = "\"kmod_result\":{\"completion_reads\":[";
    for (const auto state : states) {
        if (json.back() != '[') json += ',';
        json += adl_mmio::hex(state,16);
    }
    return json + ']' + extra + '}';
}
IntelMemorySnapshot accept(const std::string &input) {
    const auto result = parseIntelMemoryCapture(input);
    assert(result.valid && !result.error && result.offline && result.adlMmioGroup);
    const auto output = intelMemoryJson(result);
    const auto saved = parseIntelMemoryCapture(output);
    assert(saved.valid && !saved.error && intelMemoryJson(saved) == output);
    ++cases;
    return result;
}
Json fields(const IntelMemorySnapshot &s) {
    const auto encoded = intelMemoryJson(s);
    return capture_json::Parser(encoded).parse().at("fields");
}
void reject(const std::string &input) {
    const auto result = parseIntelMemoryCapture(input);
    assert(!result.valid && result.error);
    ++cases;
}

void rowBitsAndBanks() {
    for (unsigned mask = 0; mask < 16; ++mask) {
        const auto s = accept(capture(sampleReads(),mask,publish));
        assert(s.adlPresenceMask == mask && s.adlTppdOffset == (mask & 3 ? 0xe000u : 0x1e000u));
        const auto result = fields(s);
        for (unsigned i = 0; i < 5; ++i) {
            assert(!s.values[i].error && s.values[i].encoded == expected[i]);
            assert(result.items[i].at("display").text == std::to_string(expected[i]));
        }
    }
    for (unsigned i = 0; i < 5; ++i) {
        for (unsigned bit = 0; bit < 32; ++bit) {
            auto reads = sampleReads();
            reads[i] = raw(1u << bit);
            const auto s = accept(capture(reads,1,publish));
            for (unsigned j = 0; j < 5; ++j) {
                const unsigned value = bit < lows[i] || bit > highs[i] ? 0 : (1u << (bit-lows[i]));
                assert(s.values[j].encoded == (i == j ? value : expected[j]));
            }
        }
    }
}

void accessorAndPublication() {
    auto reads = sampleReads();
    const auto prefix = ",\"following_read\":{\"offset\":\"0x0000e074\",";
    const auto wait = kmod({0,UINT64_C(0x100000001),2});
    const auto s = accept(capture(reads,1,prefix + wait + '}' + timedOut));
    for (const auto &field : fields(s).items) assert(field.at("display").kind == Json::Null);
    reject(capture(reads,1,prefix + wait + '}' + publish));
    reject(capture(reads,0,prefix + wait + '}'));
    reject(capture(reads,1,timedOut));
    reads.pop_back();
    reject(capture(reads,1,prefix + wait + '}'));
    reject(capture(reads,1,publish));
    for (unsigned i = 0; i < 5; ++i) {
        reads = sampleReads();
        reads[i] = "\"mapping_failed\":true";
        auto result = fields(accept(capture(reads,1,publish))).items[i];
        assert(result.at("display").text == "0" && result.at("confirmed").text == "false");
        reads[i] = raw(0);
        result = fields(accept(capture(reads,1,publish))).items[i];
        assert(result.at("display").text == "0" && result.at("confirmed").text == "true");
        reads[i] = kmod({1});
        result = fields(accept(capture(reads,1,publish))).items[i];
        assert(result.at("display").kind == Json::Null && result.at("status").text == "completed_value_unknown");
        reads[i] = kmod({UINT64_C(0x100000001),1},",\"returned_word\":\"0x12345678ffffffff\",\"request_status\":\"error\"");
        result = fields(accept(capture(reads,1,publish))).items[i];
        assert(result.at("display").text == std::to_string((1u << (highs[i]-lows[i]+1))-1) &&
               result.at("confirmed").text == "false" && result.at("samples_consumed").text == "2");
        reads[i] = "\"read_error\":true";
        assert(fields(accept(capture(reads,1,publish))).items[i].at("display").kind == Json::Null);
        reads[i] = "\"mapped_word_missing\":true";
        result = fields(accept(capture(reads,1,publish))).items[i];
        assert(result.at("display").kind == Json::Null && result.at("status").text == "mapped_word_missing");
        reads[i] = wait;
        reject(capture(reads,1,publish));
        reads.resize(i+1);
        result = fields(accept(capture(reads,1,timedOut))).items[i];
        assert(result.at("status").text == "capture_timeout" && result.at("buffered").kind == Json::Null);
        reads[i] = "\"mapping_unobserved\":true";
        auto missing = fields(accept(capture(reads,1)));
        assert(missing.items[i].at("status").text == "mapping_unobserved");
        if (i+1 < 5) assert(missing.items[i+1].at("status").text == "not_reached_in_trace");
        reject(capture(reads,1,publish));
    }
    auto states = std::vector<std::uint64_t>(102,0);
    states.push_back(1);
    reads = sampleReads();
    reads[0] = kmod(states,",\"returned_word\":\"0x00000000ffffffeb\"");
    assert(fields(accept(capture(reads,1,publish))).items[0].at("samples_consumed").text == "103");
}

std::string mailbox(unsigned mask, unsigned target, unsigned count = 1, std::uint64_t last = UINT64_C(0x12000000)) {
    std::string out = "\"mailbox\":{\"rtl\":" + rtl(mask) + ",\"selected_row\":0,\"request\":" +
                      adl_mmio::hex(std::uint64_t(0x8000081e | (target<<16))<<32,16) + ",\"reads\":[";
    for (unsigned i = 0; i < count; ++i) {
        if (i) out += ',';
        out += adl_mmio::hex(i+1 == count ? last : UINT64_C(0x8000000045000000),16);
    }
    return out + "]}";
}
void dualSource() {
    const std::string sources = ",\"trefsbrd_sources\":{";
    const std::string mmio = "\"mmio\":{\"offset\":\"0x0000e008\",\"raw\":\"0x90000000\"}";
    const std::string mmio1 = "\"mmio\":{\"offset\":\"0x0001e008\",\"raw\":\"0x90000000\"}";
    const unsigned targets[]{1,3,2,4};
    for (unsigned slot = 0; slot < 4; ++slot) {
        for (unsigned bank = 0; bank < 2; ++bank) {
            const auto pair = (bank ? mmio1 : mmio) + ',' + mailbox(1u << slot,targets[slot]);
            const auto s = accept(capture(sampleReads(),bank ? 4 : 1,sources+pair+'}'+publish));
            assert(std::string(adl_reset::comparison(s)) == "different" && s.adlTargetId == targets[slot]);
            const auto row = fields(s);
            assert(row.items[5].at("display").text == "144" && row.items[6].at("display").text == "18");
        }
    }
    const auto pair = [&](unsigned count, std::uint64_t last, bool published) {
        return accept(capture(sampleReads(),1,sources+mmio+','+mailbox(1,1,count,last)+'}'+(published ? publish : "")));
    };
    auto s = pair(101,UINT64_C(0x90000000),true);
    assert(std::string(adl_reset::comparison(s)) == "same" && s.values[6].error == 0);
    s = pair(101,UINT64_C(0x8000000045000000),true);
    assert(std::string(adl_reset::comparison(s)) == "unconfirmed" && s.values[6].error == -ETIMEDOUT &&
           fields(s).items[6].at("buffered").text == "69" && fields(s).items[6].at("display").text == "69");
    s = pair(100,UINT64_C(0x8000000045000000),true);
    auto rows = fields(s);
    assert(std::string(adl_reset::comparison(s)) == "unpublished" && rows.items[6].at("display").kind == Json::Null &&
           rows.items[6].at("buffered").kind == Json::Null && rows.items[6].at("last_reply").text == "0x8000000045000000");
    assert(rows.items[5].at("buffered").text == "144" && rows.items[5].at("display").text == "144");
    s = pair(1,UINT64_C(0x800000003a000045),false);
    rows = fields(s);
    assert(rows.items[6].at("last_reply").text == "0x800000003a000045" &&
           rows.items[6].at("buffered").kind == Json::Null && rows.items[6].at("display").kind == Json::Null);
    assert(rows.items[5].at("buffered").text == "144" && rows.items[5].at("display").kind == Json::Null);
    s = pair(1,UINT64_C(0x3d0000000),true);
    assert(s.values[6].error == -EIO && fields(s).items[6].at("display").text == "208");
    s = pair(1,UINT64_C(0x45000000),false);
    assert(fields(s).items[5].at("display").kind == Json::Null && fields(s).items[6].at("display").text == "69");
    s = pair(0,0,true);
    assert(std::string(adl_reset::comparison(s)) == "missing");
    accept(capture(sampleReads(),1,sources+mmio+'}'+publish));
    accept(capture({},1,sources+mailbox(1,1)+'}'));
    reject(capture(sampleReads(),1,sources+mmio+','+mailbox(2,1)+'}'));
    reject(capture(sampleReads(),1,sources+mmio+','+mailbox(0,1)+'}'));
    reject(capture(sampleReads(),1,sources+mmio+','+mailbox(1,1,102)+'}'));
    reject(capture(sampleReads(),1,sources+mmio1+'}'));
    reject(capture({},1,sources+'}'));
    const auto priorWait = "\"mmio\":{\"offset\":\"0x0000e008\","+kmod({0})+'}';
    reject(capture(sampleReads(),1,sources+priorWait+'}'));
    s = accept(capture({},1,sources+priorWait+','+mailbox(1,1)+'}'+timedOut));
    assert(fields(s).items[0].at("status").text == "not_reached_in_trace" && s.values[6].encoded == 18);
}
}

int main() {
    rowBitsAndBanks();
    accessorAndPublication();
    dualSource();
    std::cout << "Z790 reset timing and trefsbrd source cases passed: " << cases << '\n';
}
