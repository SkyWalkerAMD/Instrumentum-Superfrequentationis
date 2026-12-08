// SPDX-License-Identifier: GPL-2.0-only
#include "r6_z790_a.h"
#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>

using namespace octool::core;
namespace {
using capture_json::Json;
using Reads = std::vector<std::string>;
const std::array<const char *,11> labels{{"reset_on_command","reset_delay","tCAL","tXPDLL","tXP",
    "tAONPD","tZQCS","oref_ri","refresh_hp_wm","refresh_panic_wm","tREFIx9"}};
const std::array<unsigned,11> offsets{{0xe0bc,0xe0bc,0xe088,0xe050,0xe050,0xe074,0xe448,0xe438,0xe438,0xe438,0xe438}};
const std::array<unsigned,6> low{{0,10,0,8,12,24}}, high{{5,20,7,11,15,31}};
const std::array<unsigned,6> baseline{{0xffffffcb,0xfff557ff,0xffffff82,0xfffff6ff,0xffffbfff,0x39ffffff}};
const std::array<unsigned,6> numbers{{11,1365,130,6,11,57}};
const std::string published = ",\"set_text_observed\":true";
const std::string pending = "\"kmod_result\":{\"completion_reads\":[\"0x0000000000000000\",\"0x0000000100000001\"]}";
std::set<std::string> accepted, refused;

std::string raw(std::uint32_t v) { return "\"raw\":" + adl_mmio::hex(v,8); }

std::string rtl(unsigned mask) {
    std::string text = "[";
    for (unsigned i = 0; i < 4; ++i) {
        if (i) text += ',';
        text += mask & (1u << i) ? "\"0x1919191919191900\"" : "\"0xffffffffffffffff\"";
    }
    return text + ']';
}

Reads typical() {
    Reads sequence(5,raw(0));
    for (const auto value : baseline) sequence.push_back(raw(value));
    return sequence;
}

std::string capture(const Reads &reads, unsigned mask, const std::string &extras = "") {
    std::string out = "{\"format\":\"octool-intel-adl-refresh-rows-v1\",\"cpu\":\"intel-06_b7\","
        "\"host_bridge\":\"8086:a700\",\"rtl\":" + rtl(mask) + ",\"mmio_reads\":[";
    for (std::size_t i = 0; i < reads.size(); ++i) {
        if (i) out += ',';
        out += std::string("{\"field\":\"") + labels[i] + "\",\"offset\":" +
            adl_mmio::hex(offsets[i] + (mask & 3u ? 0u : 0x10000u),8) + "," + reads[i] + "}";
    }
    return out + ']' + extras + '}';
}

Json decode(const std::string &input) {
    const auto lift = parseIntelMemoryCapture(input);
    assert(lift.valid && !lift.error && lift.offline && lift.adlMmioGroup);
    const auto text = intelMemoryJson(lift);
    const auto imported = parseIntelMemoryCapture(text);
    assert(imported.valid && !imported.error && intelMemoryJson(imported) == text);
    accepted.insert(input);
    return capture_json::Parser(text).parse();
}

void reject(const std::string &input) {
    const auto lift = parseIntelMemoryCapture(input);
    assert(!lift.valid && lift.error);
    refused.insert(input);
}

void sameValue(const Json &node, unsigned expected) {
    assert(node.kind == Json::Number && node.text == std::to_string(expected));
}

void banksAndBits() {
    const auto reads = typical();
    for (unsigned mask = 0; mask < 16; ++mask) {
        for (unsigned type = 0; type < 2; ++type) {
            const auto page = decode(capture(reads,mask,published+",\"simulated_d800_type\":"+std::to_string(type)));
            const auto &rows = page.at("fields").items;
            assert(rows.size() == labels.size() && rows[6].at("name").text == "tZQCS");
            for (std::size_t j = 0; j < numbers.size(); ++j) {
                const auto &row = rows[5+j];
                assert(row.at("name").text == labels[5+j]);
                sameValue(row.at("display"),numbers[j]);
                sameValue(row.at("buffered"),numbers[j]);
                sameValue(row.at("low"),low[j]);
                sameValue(row.at("high"),high[j]);
            }
            assert(!page.has("adl_times_layout"));
        }
    }
    for (std::size_t j = 0; j < numbers.size(); ++j) {
        for (unsigned bit = 0; bit < 32; ++bit) {
            for (unsigned invert = 0; invert < 2; ++invert) {
                const auto pattern = (UINT32_C(1) << bit) ^ (invert ? UINT32_MAX : 0u);
                auto sample = reads;
                sample[j+5] = raw(pattern);
                const auto page = decode(capture(sample,invert ? 4 : 1,published));
                for (std::size_t k = 0; k < numbers.size(); ++k) {
                    const auto expected = k == j ? (pattern >> low[k]) & ((1u << (high[k]-low[k]+1))-1u) : numbers[k];
                    sameValue(page.at("fields").items[k+5].at("display"),expected);
                }
            }
        }
    }
}

std::string sequenceEnd(unsigned offset, const std::string &value) {
    return ",\"following_read\":{\"offset\":" + adl_mmio::hex(offset,8) + ',' + value + '}';
}

void observations() {
    for (std::size_t i = 5; i < labels.size(); ++i) {
        auto reads = typical();
        reads[i] = "\"mapping_failed\":true";
        auto page = decode(capture(reads,3,published));
        auto row = page.at("fields").items[i];
        sameValue(row.at("display"),0);
        assert(row.at("confirmed").text == "false");
        reads[i] = "\"mapped_word_missing\":true";
        page = decode(capture(reads,3,published));
        row = page.at("fields").items[i];
        assert(row.at("confirmed").text == "false" && row.at("buffered").kind == Json::Null);
        reads[i] = "\"kmod_result\":{\"completion_reads\":[\"0x0000000000000001\"]}";
        page = decode(capture(reads,3,published));
        row = page.at("fields").items[i];
        assert(row.at("status").text == "completed_value_unknown" && row.at("display").kind == Json::Null);
        reads[i] = "\"kmod_result\":{\"completion_reads\":[\"0x0000000100000001\",\"0x0000000000000001\"],"
                   "\"returned_word\":\"0x12345678ffffffff\",\"request_status\":\"error\"}";
        page = decode(capture(reads,3,published));
        row = page.at("fields").items[i];
        assert(row.at("status").text == "request_error_with_value" && row.at("samples_consumed").text == "2");
        sameValue(row.at("display"),(1u << (high[i-5]-low[i-5]+1))-1u);
        reads[i] = pending;
        reject(capture(reads,3,published));
        reads.resize(i+1);
        page = decode(capture(reads,3,",\"capture_timeout\":true"));
        row = page.at("fields").items[i];
        assert(row.at("status").text == "capture_timeout");
        for (const auto &item : page.at("fields").items) assert(item.at("display").kind == Json::Null);
        if (i+1 < labels.size()) assert(page.at("fields").items[i+1].at("status").text == "not_reached_in_trace");
    }
    const auto reads = typical();
    const auto end = sequenceEnd(0x1e440,pending);
    const auto waiting = decode(capture(reads,8,end+",\"capture_timeout\":true"));
    const auto &rows = waiting.at("fields").items;
    for (std::size_t j = 0; j < numbers.size(); ++j) {
        sameValue(rows[j+5].at("buffered"),numbers[j]);
        assert(rows[j+5].at("display").kind == Json::Null);
    }
    reject(capture(reads,8,end+published));
    reject(capture(reads,8,sequenceEnd(0xe440,pending)));
    reject(capture(reads,8,sequenceEnd(0x1e074,pending)));
    reject(capture(reads,8,",\"capture_timeout\":true"));
    reject(capture(Reads(5,raw(0)),8,end));
    reject(capture(reads,8,",\"simulated_d800_type\":8"));
    reject(capture(reads,8,",\"simulated_d800_type\":true"));
    auto swapped = capture(reads,3,published);
    swapped.replace(swapped.find("refresh_hp_wm"),13,"refresh_panic_wm");
    reject(swapped);
}

std::string mail(unsigned mask, unsigned selected, unsigned target, unsigned count, std::uint64_t last) {
    std::string out = "\"mailbox\":{\"rtl\":" + rtl(mask) + ",\"selected_row\":" + std::to_string(selected) +
        ",\"request\":" + adl_mmio::hex(std::uint64_t(0x8000011e | (target << 16)) << 32,16) + ",\"reads\":[";
    for (unsigned i = 0; i < count; ++i) {
        if (i) out += ',';
        out += adl_mmio::hex(i+1 == count ? last : UINT64_C(0x8000000000000002),16);
    }
    return out + "]}";
}

void pairs() {
    const std::string pair = ",\"trefi_sources\":{";
    const auto reads = typical();
    const unsigned targets[] = {1,3,2,4};
    for (unsigned mask = 1; mask < 16; ++mask) {
        unsigned selected = 0;
        for (unsigned slot = 0; slot < 4; ++slot) {
            if (!(mask & (1u << slot))) continue;
            for (unsigned bank = 0; bank < 2; ++bank) {
                const auto mmio = "\"mmio\":{\"offset\":" + adl_mmio::hex(0xe43c + (bank << 16),8) +
                                  ",\"raw\":\"0xdeab4567\"},";
                const auto page = decode(capture(reads,bank ? 4 : 1,pair+mmio+mail(mask,selected,targets[slot],1,0xa7811020)+'}'+published));
                const auto &rows = page.at("fields").items;
                assert(rows.size() == 13 && page.at("trefi_comparison").text == "different");
                sameValue(rows[11].at("display"),214375);
                sameValue(rows[12].at("display"),69664);
                sameValue(rows[12].at("target_id"),targets[slot]);
                assert(rows[12].at("display_scope").text == "method_formatter");
                sameValue(page.at("adl_times_layout").at("stored_label_count"),41);
            }
            ++selected;
        }
    }
    const std::string mmio = "\"mmio\":{\"offset\":\"0x0000e43c\",\"raw\":\"0xffffffff\"}";
    for (const auto count : {0u,1u,99u,100u,101u}) {
        for (const auto last : {UINT64_C(0x800000000003ffff), UINT64_C(0x000000030003ffff), UINT64_C(0x000000000003ffff)}) {
            const auto page = decode(capture(reads,1,pair+mmio+','+mail(1,0,1,count,last)+'}'+published));
            const auto &out = page.at("fields").items[12];
            const bool complete = count && (!(last >> 63) || count == 101);
            if (complete) sameValue(out.at("display"),262143);
            else assert(out.at("display").kind == Json::Null && out.at("buffered").kind == Json::Null);
            const bool confirmed = complete && last == 0x3ffff;
            assert(out.at("confirmed").text == (confirmed ? "true" : "false"));
            if (count) assert(out.at("last_reply").kind == Json::String);
            else assert(out.at("last_reply").kind == Json::Null);
        }
    }
    reject(capture({},1,pair+mail(0,0,1,1,0)+'}'));
    reject(capture({},1,pair+mail(2,0,1,1,0)+'}'));
    reject(capture({},1,pair+mail(1,0,1,102,0)+'}'));
    reject(capture({},1,pair+"}"));
    reject(capture({},1,",\"trefsbrd_sources\":{}"));
    auto wrongIndex = mail(1,0,1,1,42);
    wrongIndex.replace(wrongIndex.find("8001011e"),8,"8001081e");
    reject(capture({},1,pair+wrongIndex+'}'));
    reject(capture(reads,1,pair+"\"mmio\":{\"offset\":\"0x0000e438\",\"raw\":\"0xffffffff\"}}"+published));
    const auto waiting = pair + "\"mmio\":{\"offset\":\"0x0000e43c\"," + pending + "}," + mail(2,0,3,1,15) + "}";
    reject(capture(reads,1,waiting));
    const auto page = decode(capture({},1,waiting+",\"capture_timeout\":true"));
    assert(page.at("fields").items[0].at("status").text == "not_reached_in_trace");
    sameValue(page.at("fields").items[12].at("display"),15);
    const auto early = decode(capture(reads,1,pair+mmio+','+mail(1,0,1,1,16)+'}'+sequenceEnd(0xe440,pending)));
    assert(early.at("trefi_comparison").text == "unpublished");
    sameValue(early.at("fields").items[11].at("buffered"),262143);
    assert(early.at("fields").items[11].at("display").kind == Json::Null);
    sameValue(early.at("fields").items[12].at("display"),16);
}
}

int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "--decode") {
        std::ifstream file(argv[2],std::ios::binary);
        if (!file) return 2;
        const std::string captureText{std::istreambuf_iterator<char>(file),std::istreambuf_iterator<char>()};
        const auto result = parseIntelMemoryCapture(captureText);
        if (!result.valid || result.error) {
            std::cerr << result.detail << '\n';
            return 1;
        }
        std::cout << intelMemoryJson(result) << '\n';
        return 0;
    }
    if (argc != 1) return 2;
    banksAndBits();
    observations();
    pairs();
    std::cout << accepted.size() << " distinct valid Z790 refresh timing inputs, " << refused.size()
              << " distinct invalid captures rejected\n";
}
