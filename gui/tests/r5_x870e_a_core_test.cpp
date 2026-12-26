// SPDX-License-Identifier: GPL-2.0-only
#include "amd_pm.h"
#include "bounded_json.h"
#include "r4_x870e_a.h"
#include <cassert>
#include <cerrno>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace octool::core;
namespace {
using Bytes = std::vector<std::uint8_t>;
using capture_json::Json;
unsigned cases = 0;
Json json(const std::string &text) { return capture_json::Parser(text, amdPmCaptureMaximumBytes, 65536).parse(); }
unsigned u(const Json &object, const char *key) { return capture_json::uint(object.at(key), UINT32_MAX); }
void put(Bytes &bytes, unsigned at, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes.at(at+i) = static_cast<std::uint8_t>(value >> (8*i));
}
std::string fixture() {
    const std::string path = __FILE__;
    std::ifstream file(path.substr(0,path.find_last_of("/\\")+1) +
                       "../../analysis/fixtures/x870e-pm-producers-r5.json", std::ios::binary);
    assert(file.good());
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}
std::string replaced(std::string source, const std::string &oldText, const std::string &newText) {
    const auto at = source.find(oldText);
    assert(at != std::string::npos);
    source.replace(at,oldText.size(),newText);
    return source;
}
void powerTag() {
    for (std::uint32_t version : {0x620105u,0x620205u}) {
        Bytes bytes(amdPmTableSize(version));
        put(bytes, GranitePmPowerTagOffset-4, 0x20204341);
        put(bytes, GranitePmPowerTagOffset+4, 0x20204344);
        for (unsigned flag=0; flag<256; ++flag) {
            put(bytes, GranitePmPowerTagOffset, flag ? 0x20204344 : 0x20204341);
            const auto tag = decodeGranitePmPowerTag(bytes);
            assert(tag.byteCount == 4 && tag.label == (flag ? "DC  " : "AC  "));
            assert(tag.bytesHex == (flag ? "44432020" : "41432020"));
            const auto input = json("{\"previous_flag\":" + std::to_string(flag) +
                ",\"permit_byte\":0,\"requested_flag\":" + std::to_string(flag ? 0u : 1u) + "}");
            const auto out = json(compareGranitePmPowerTag(input,tag).resultJson);
            assert(u(out,"flag_after")==flag && out.at("matches_table").text=="true");
            ++cases;
        }
        for (unsigned prior : {0u,1u,128u}) for (unsigned request : {0u,1u})
            for (unsigned permit : {0u,1u,2u,255u}) {
                const unsigned expected = permit == 1 ? request : prior;
                put(bytes, GranitePmPowerTagOffset, expected ? 0x20204344 : 0x20204341);
                const auto input = "{\"previous_flag\":" + std::to_string(prior) +
                    ",\"permit_byte\":" + std::to_string(permit) + ",\"requested_flag\":" +
                    std::to_string(request) + "}";
                const auto out = json(compareGranitePmPowerTag(json(input),decodeGranitePmPowerTag(bytes)).resultJson);
                assert(u(out,"flag_after") == expected && u(out,"response_code") == (permit==1 ? 1u : 255u));
                assert(out.at("matches_table").text == "true" && out.at("firmware_label").text == (expected ? "DC  " : "AC  "));
                ++cases;
            }
        for (std::uint32_t value : {0u,0x41432020u,0x20430041u,0x20204361u,0xffffffffu}) {
            put(bytes,GranitePmPowerTagOffset,value);
            const auto &tag = decodeAmdPm(bytes,version).commonPowerTag;
            assert(tag.label.empty() && tag.byteCount == 4 && tag.bytesHex.size() == 8);
            ++cases;
        }
    }
    Bytes truncated(GranitePmPowerTagOffset);
    std::string expected;
    for (unsigned available=0; available<4; ++available) {
        const auto pm = decodeAmdPm(truncated,0x620105);
        assert(pm.error == -EMSGSIZE && pm.commonPowerTag.label.empty() && pm.commonPowerTag.bytesHex == expected);
        assert(pm.commonPowerTag.byteCount == available && pm.fields.empty());
        truncated.push_back(available == 0 ? 0x44 : available == 1 ? 0x43 : 0x20);
        expected += available == 0 ? "44" : available == 1 ? "43" : "20";
        ++cases;
    }
    assert(decodeAmdPm(truncated,0x620205).commonPowerTag.label=="DC  ");
    auto partial = truncated; partial.pop_back();
    const auto setter = json("{\"previous_flag\":0,\"permit_byte\":1,\"requested_flag\":1}");
    assert(json(compareGranitePmPowerTag(setter,decodeGranitePmPowerTag(partial)).resultJson).at("matches_table").kind == Json::Null);
    ++cases;
}

struct Oracle {
    unsigned gate, elapsed, shift;
    std::uint32_t low, high, tag, prior, parameter, count, source, word;
};
// Final words and count/source state from the original MP5 producer and
// exporter in replay-r5-x870e-a.py. The doubled collection changes parameter
// before collecting the retained source for its second time.
const Oracle originals[] = {
    {1,8,1,3,0,0x20,0,0x40800000,2,0x41480000,0x38c80000},
    {0,16,8,0x87654321,1,0x321,0,0x41800000,0,0x41580000,0x38d80000},
    {0x80,0,1,0xffffffff,1,0x789,42,0x40800000,42,0x41580000,0x38d80000},
    {255,16,8,0x30,0,0x135,0xfffffff0,0x44800000,0x400,0x44cb2000,0x3f250a00},
    {1,8,16,0x12345678,1,0x00f,0,0x40800000,0x11235,0x50563968,0x47d63968},
    {1,16,1,0x12345678,2,0x3f0,13,0x40800000,0x91a2b3d,0x4de38e38,0x45638e38},
    {1,8,2,0x12345678,1,0x220,7,0x41800000,0xc48d159e,0x50198e39,0x47998e39},
    {1,8,31,0xffffffff,1,0x200,0x12345,0x44800000,4,0xdbc7ff1d,0xd6227f48},
    {1,8,32,0x12345678,1,0x1f0,2,0x41800000,0x1234567a,0x4d638e39,0x44e38e39},
    {1,8,1,3,0,0xfffffc2f,0,0x40800000,2,0x41480000,0x38c80000}
};
std::string inputFor(const Oracle &v,unsigned mask,unsigned target) {
    const std::uint32_t before = 0xfffffffcu, now = before + v.elapsed;
    return "{\"presence_mask\":" + std::to_string(mask) + ",\"target\":" + std::to_string(target) +
        ",\"previous_timer\":" + std::to_string(before) + ",\"previous_count\":" + std::to_string(v.prior) +
        ",\"previous_source_bits\":" + std::to_string(target ? 0x41580000 : 0x41480000) +
        ",\"windows\":[{\"gate\":" + std::to_string(v.gate) + ",\"timer\":" + std::to_string(now) +
        ",\"parameter_bits\":" + std::to_string(v.parameter) + ",\"shift\":" + std::to_string(v.shift) +
        ",\"counter_low\":" + std::to_string(v.low) + ",\"counter_high\":" + std::to_string(v.high) +
        ",\"counter_tag\":" + std::to_string(v.tag) + "},{\"gate\":1,\"timer\":" + std::to_string(v.gate ? now : before) +
        ",\"parameter_bits\":" + std::to_string(v.parameter == 0x41800000 ? 0x40800000 : 0x41800000) + "}]}";
}
void producer() {
    for (unsigned mask : {1u,2u,3u}) for (unsigned target=0; target<2; ++target) {
        if (!(mask & (1u << target))) continue;
        const unsigned version = mask == 3 ? 0x620205u : 0x620105u;
        const unsigned slot = mask == 3 ? target : 0u;
        // These are the original traced scatter addresses for row 8.
        const unsigned at = mask == 3 ? 0x974 + 4*slot : 0x714;
        Bytes bytes(amdPmTableSize(version));
        for (const auto &v : originals) {
            const bool updated = v.gate && v.elapsed;
            const auto expectedWord = !target && !updated ? 0x38c80000u : v.word;
            const auto expectedSource = !target && !updated ? 0x41480000u : v.source;
            put(bytes,at,expectedWord);
            const auto input = json(inputFor(v,mask,target));
            const auto comparison = compareGranitePmRow8(input,version,bytes);
            const auto output = json(comparison.resultJson);
            assert(u(output,"simulated_word")==expectedWord && u(output,"captured_word")==expectedWord);
            assert(u(output,"byte_offset")==at && u(output,"slot")==slot && u(output,"target")==target);
            assert(output.at("matches_table").text=="true" && output.at("same_boot_verified").text=="false");
            assert(output.at("legacy_quirk").text==GranitePmRow8RetentionQuirk);
            const auto &s = output.at("windows").items;
            assert(s.size()==2 && s[0].at("source_updated").text==(updated ? "true" : "false"));
            assert(s[1].at("source_updated").text=="false");
            for (const auto &state : s) {
                assert(u(state,"count_after")==v.count && u(state,"source_bits")==expectedSource);
                assert(u(state,"timer_after")==(v.gate ? 0xfffffffcu + v.elapsed : 0xfffffffcu));
            }
            assert(compareGranitePmRow8(json(comparison.inputJson),version,bytes).resultJson==comparison.resultJson);
            ++cases;
        }
    }
}
void capture() {
    const auto source = fixture();
    const auto pm = parseAmdPmCapture(source);
    assert(!pm.error && pm.commonPowerTag.label=="DC  ");
    assert(u(json(pm.row8Comparison.resultJson),"simulated_word")==0x38c80000);
    assert(u(json(pm.powerTagComparison.resultJson),"flag_after")==128);
    const auto exported = amdPmJson(pm);
    const auto imported = parseAmdPmCapture(exported);
    assert(!imported.error && imported.row8Comparison.resultJson==pm.row8Comparison.resultJson);
    assert(imported.powerTagComparison.resultJson==pm.powerTagComparison.resultJson);
    ++cases;
    const auto spoofed = replaced(replaced(exported,"\"simulated_word\":952631296","\"simulated_word\":47"),
                                  "\"response_code\":255","\"response_code\":1");
    const auto recomputed = parseAmdPmCapture(spoofed);
    assert(!recomputed.error && recomputed.row8Comparison.resultJson==pm.row8Comparison.resultJson);
    assert(recomputed.powerTagComparison.resultJson==pm.powerTagComparison.resultJson);
    ++cases;
    auto mismatch = pm.raw;
    put(mismatch,0x714,0xaf9b7843);
    auto in = json(pm.row8Comparison.inputJson);
    assert(json(compareGranitePmRow8(in,pm.version,mismatch).resultJson).at("matches_table").text=="false");
    ++cases;
    for (const auto &invalid : {replaced(source,"\"target\": 1","\"target\": 0"),
                                replaced(source,"\"presence_mask\": 2","\"presence_mask\": 3"),
                                replaced(source,"\"gate\": 128","\"gate\": 256"),
                                replaced(source,"\"gate\": 1","\"gate\": -1"),
                                replaced(source,"\"timer\": 4,","\"timer\": 3,"),
                                replaced(source,"\"parameter_bits\": 1082130432","\"parameter_bits\": 1077936128"),
                                replaced(source,"\"parameter_bits\": 1082130432","\"parameter_bits\": 2139095040"),
                                replaced(source,"\"parameter_bits\": 1082130432","\"parameter_bits\": 0, \"parameter_reciprocal_bits\": 0"),
                                replaced(source,"\"parameter_bits\": 1082130432","\"parameter_bits\": 1082130432, \"elapsed_reciprocal_bits\": 0"),
                                replaced(source,"\"permit_byte\": 2","\"permit_byte\": 256"),
                                replaced(source,"\"requested_flag\": 0","\"requested_flag\": 2")}) {
        const auto result = parseAmdPmCapture(invalid);
        assert(result.error==-EINVAL && result.row8Comparison.resultJson.empty() && result.powerTagComparison.resultJson.empty());
        ++cases;
    }
    // Explicit captured reciprocal for a non-power-of-two K can be replayed.
    const auto explicitInput = replaced(pm.row8Comparison.inputJson,"\"parameter_bits\":1082130432",
        "\"parameter_bits\":1077936128,\"parameter_reciprocal_bits\":1051372203");
    const auto explicitResult = compareGranitePmRow8(json(explicitInput),pm.version,pm.raw);
    assert(!explicitResult.resultJson.empty());
    assert(compareGranitePmRow8(json(explicitResult.inputJson),pm.version,pm.raw).resultJson==explicitResult.resultJson);
    ++cases;
    const auto start = pm.row8Comparison.inputJson.find("\"windows\":[");
    const auto base = pm.row8Comparison.inputJson.substr(0,start);
    const auto empty = json(compareGranitePmRow8(json(base+"\"windows\":[]}"),pm.version,pm.raw).resultJson);
    assert(u(empty,"simulated_word")==0 && empty.at("windows").items.empty());
    ++cases;
    // The largest emitted two-target capture must be importable through the
    // same bounded PM parser. A 257th window is rejected before simulation.
    const std::string gate = "{\"gate\":0,\"timer\":0,\"parameter_bits\":1082130432}";
    std::string windows;
    for (unsigned i=0; i<256; ++i) { if (i) windows+=','; windows+=gate; }
    auto dual = decodeAmdPm(Bytes(2452),0x620205);
    const auto prefix = replaced(base,"\"presence_mask\":2","\"presence_mask\":3")+"\"windows\":[";
    dual.row8Comparison = compareGranitePmRow8(json(prefix + windows + "]}"),dual.version,dual.raw);
    const auto largest = parseAmdPmCapture(amdPmJson(dual));
    assert(!largest.error && dual.row8Comparison.resultJson==largest.row8Comparison.resultJson);
    ++cases;
    bool rejected = false;
    try { compareGranitePmRow8(json(prefix + windows + "," + gate + "]}"),dual.version,dual.raw); }
    catch (const std::invalid_argument &) { rejected = true; }
    assert(rejected);
    ++cases;
}
}
int main() {
    powerTag();
    producer();
    capture();
    std::cout << cases << " X870E row 8 and common power tag simulations passed\n";
}
