// SPDX-License-Identifier: GPL-2.0-only
#include "amd_pm.h"
#include "bounded_json.h"
#include "r4_x870e_a.h"
#include "r6_x870e_b.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using namespace octool::core;
namespace {
using capture_json::Json;
using U32 = std::uint32_t;
using Words = std::vector<U32>;
using Bytes = std::vector<std::uint8_t>;
unsigned cases = 0;

Json json(const std::string &text) { return capture_json::Parser(text, amdPmCaptureMaximumBytes, 65536).parse(); }
U32 value(const Json &object, const char *key) { return capture_json::uint(object.at(key), UINT32_MAX); }
U32 bits(float f) { U32 word; std::memcpy(&word, &f, sizeof(word)); return word; }
std::string array(const Words &v) {
    std::string out = "[";
    for (const auto n : v) { if (out.size() != 1) out += ','; out += std::to_string(n); }
    return out + ']';
}
void put(Bytes &out, std::size_t index, U32 word) {
    for (unsigned b = 0; b < 4; ++b) out.at(index * 4 + b) = static_cast<std::uint8_t>(word >> (8 * b));
}
Bytes bytes(U32 c288, U32 c289, U32 w294) {
    Bytes out(0x724);
    put(out, 288, c288); put(out, 289, c289); put(out, 294, w294);
    return out;
}
Json simulate(const std::string &key, const std::string &input, const Bytes &pm) {
    const auto observed = decodeGranitePmCommonWords(pm);
    const auto whole = json("{\"" + key + "\":" + input + '}');
    const auto first = compareGranitePmCommonServices(whole, observed);
    const auto normalized = compareGranitePmCommonServices(json(first.inputJson), observed);
    assert(first.inputJson == normalized.inputJson && first.resultJson == normalized.resultJson);
    const auto result = json(first.resultJson);
    assert(result.at("same_boot_verified").text == "false" && result.at("mp5_commit_verified").text == "false");
    return result.at(key.c_str());
}
std::string service(unsigned gate, U32 status, int overrideByte = -1) {
    return "{\"op\":\"service\",\"gate\":" + std::to_string(gate) + ",\"status\":" + std::to_string(status) +
        (overrideByte < 0 ? "" : ",\"second_latch\":" + std::to_string(overrideByte)) + '}';
}
void counter288() {
    for (unsigned gate : {0u, 128u}) for (U32 status : {0u, 0x12345600u, 1u, 2u, 3u, 4u, 5u, 255u}) {
        const bool updates = !gate && !(status & 255u);
        for (U32 old : {0u, 0x7f800001u, UINT32_MAX}) for (U32 latch : {0u, 1u, 255u}) {
            for (int injected : {-1, 0, 128}) {
                if (!updates && injected != -1) continue;
                const bool second = injected == -1 ? latch != 0 : injected != 0;
                const U32 after = old + (updates && second ? 1u : 0u);
                const auto reply = simulate("word_288", "{\"before\":" + std::to_string(old) +
                    ",\"latch\":" + std::to_string(latch) + ",\"events\":[" + service(gate, status, injected) + "]}",
                    bytes(after, ~old, 0));
                assert(value(reply,"counter_at_boundary") == after && value(reply,"remaining_latch") == (updates ? 0u : latch));
                assert(reply.at("matches_table").text == "true");
                assert((reply.at("stop").kind != Json::Null) == (!gate && (status & 255u) > 5u));
                ++cases;
            }
        }
    }
    for (U32 old : {0u, UINT32_MAX - 1, UINT32_MAX}) {
        for (const std::string seq : {"ss00", "s10", "s0s0", "ds0", "0s5", "sds0"}) {
            std::string events; U32 latch = 0, count = old;
            for (char op : seq) {
                if (!events.empty()) events += ',';
                if (op == 's') { events += "{\"op\":\"arm\"}"; latch = 1; }
                else {
                    const U32 code = op == 'd' ? 0u : static_cast<unsigned>(op - '0');
                    events += service(op == 'd' ? 1u : 0u, code);
                    if (op == '0' && latch) { ++count; latch = 0; }
                }
            }
            const auto reply = simulate("word_288", "{\"before\":" + std::to_string(old) +
                ",\"latch\":0,\"events\":[" + events + "]}", bytes(count, 0, 0));
            assert(value(reply,"counter_at_boundary") == count && value(reply,"remaining_latch") == latch);
            assert(reply.at("completed_event_states").items.size() == seq.size() && reply.at("matches_table").text == "true");
            ++cases;
        }
    }
    const auto pending = simulate("word_288",
        "{\"before\":7,\"latch\":19,\"events\":[{\"op\":\"service\",\"gate\":0,\"status\":null},{\"op\":\"arm\"}]}",
        bytes(8, 0, 0));
    assert(pending.at("stop").text == "pending_status" && pending.at("completed_event_states").items.empty());
    assert(value(pending,"counter_at_boundary") == 7 && value(pending,"remaining_latch") == 19);
    assert(pending.at("matches_table").text == "false");
    ++cases;
}
void counter289() {
    struct Test { Words ready, busy; const char *pending; unsigned used; };
    const Test tests[] = {
        {{},{}, "0x3cdba", 0}, {{0},{}, "0x3cdc9", 1}, {{0,0x7fffffffu},{}, "0x3cdc9", 2},
        {{0x80000000u},{}, "0x3ce14", 1}, {{UINT32_MAX},{0x1000}, "0x3ce22", 2},
        {{UINT32_MAX},{0x3000,0x2000}, "0x3ce22", 3}, {{0x80000000u},{0}, nullptr, 2},
        {{0,0,UINT32_MAX},{0x1000,0x2000,0x3000,0}, nullptr, 7}, {{0x80000001u},{0xffffcfffu}, nullptr, 2},
        {{0x12345678u,UINT32_MAX},{0x3000,0xffffcfffu}, nullptr, 4}
    };
    for (U32 old : {0u, 0x7f800001u, UINT32_MAX}) for (U32 flag : {0u, 1u, 128u}) for (const auto &t : tests) {
        const bool completed = flag && !t.pending;
        const U32 after = old + (completed ? 1u : 0u);
        const auto reply = simulate("word_289", "{\"before\":" + std::to_string(old) + ",\"caller_flag\":" +
            std::to_string(flag) + ",\"ready\":" + array(t.ready) + ",\"busy\":" + array(t.busy) + '}', bytes(~old, after, 0));
        assert(reply.at("ack_seen").text == "true" && reply.at("matches_table").text == "true");
        assert(value(reply,"counter_at_boundary") == after && value(reply,"remaining_caller_flag") == (completed ? 0u : flag));
        assert(value(reply,"consumed_register_replies") == (flag ? t.used : 0u));
        if (flag && t.pending) assert(reply.at("pending_read_rva").text == t.pending);
        else assert(reply.at("pending_read_rva").kind == Json::Null);
        ++cases;
    }
}
void value294() {
    struct Choice { unsigned state, status, tag, index, fallback; };
    std::vector<Choice> choices;
    for (unsigned i=0; i<256; ++i) choices.push_back({3,1,i,(i*37+13)&255u,i^0xa5u});
    for (unsigned i=0; i<256; ++i) choices.push_back({3,1,0,i,(i*61)&255u});
    for (unsigned state : {0u,1u,2u,3u,4u,255u}) for (unsigned status : {0u,2u,3u,255u})
        for (unsigned tag : {0u,117u}) choices.push_back({state,status,tag,193,241});
    const U32 old[] = {0x7f800001u,0x80000000u,0x00000001u,0xbf800000u};
    for (std::size_t k = 0; k < choices.size(); ++k) {
        const auto &c = choices[k];
        const Words prior{0x40400000u,0x40800000u,0x40a00000u};
        const bool updated = c.state == 3 && c.status == 1;
        const auto pm = updated ? bits(0.1f * static_cast<float>(c.tag)) : old[k%4];
        const auto expected = updated ? Words(3, c.tag ? pm : bits(static_cast<float>(c.fallback))) : prior;
        const auto reply = simulate("word_294", "{\"state\":" + std::to_string(c.state) +
            ",\"status\":" + std::to_string(c.status) + ",\"reply_word\":" + std::to_string((c.tag<<24)|0x778899u) +
            ",\"fallback_index\":" + std::to_string(c.index) + ",\"fallback_byte\":" + std::to_string(c.fallback) +
            ",\"before_bits\":" + std::to_string(old[k%4]) + ",\"before_mirror_bits\":" + array(prior) + '}', bytes(0,0,pm));
        assert(value(reply,"pm_bits") == pm && reply.at("matches_table").text == "true");
        assert(reply.at("updated").text == (updated ? "true" : "false"));
        const auto &mirrors = reply.at("mirror_bits").items;
        assert(mirrors.size() == 3);
        for (std::size_t i=0;i<3;++i) assert(capture_json::uint(mirrors[i],UINT32_MAX) == expected[i]);
        if (updated && !c.tag) {
            assert(value(reply,"fallback_address") == 0xd24cu + c.index);
            assert(reply.at("legacy_quirk").text == "granite_smu_common_294_zero_reply_hides_fallback");
        } else assert(reply.at("fallback_address").kind == Json::Null && reply.at("legacy_quirk").kind == Json::Null);
        ++cases;
    }
}
std::string fixture(const std::string &file) {
    const std::string source = __FILE__;
    std::ifstream in(source.substr(0,source.find_last_of("/\\")+1) + "../../analysis/fixtures/" + file, std::ios::binary);
    assert(in);
    return {std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>()};
}
void prefixes() {
    const std::array<unsigned,3> indices{{288,289,294}};
    for (unsigned mask : {1u,2u,3u}) {
        const unsigned version = mask == 3 ? 0x620205u : 0x620105u;
        auto data = bytes(0x7f800001u,0x01000001u,0x80000000u);
        data.resize(amdPmTableSize(version));
        AmdGraniteCoreStatus hob; hob.valid=true; hob.presenceMask=mask;
        for (unsigned n : {0u,1152u,1153u,1154u,1155u,1156u,1157u,1158u,1159u,1160u,
                           1176u,1177u,1178u,1179u,1180u,1204u}) {
            const Bytes part(data.begin(),data.begin()+n);
            const auto words = decodeGranitePmCommonWords(part);
            const auto decoded = json(granitePmCommonWordsJson(words));
            for (const auto index : indices) {
                const auto &v=decoded.at(("word_"+std::to_string(index)).c_str());
                const unsigned available=n>4*index?std::min(n-4*index,4u):0u;
                assert(value(v,"byte_count")==available && value(v,"byte_offset")==4*index);
                assert((v.at("raw_word").kind==Json::Null)==(available<4));
                assert(v.at("raw_bytes").text.size()==2*available);
            }
            const auto row = compareAmdGraniteHobPmTargetRow(hob,part,version,8);
            assert(row.error==-EMSGSIZE && granitePmCommonWordsJson(row.commonServiceWords)==granitePmCommonWordsJson(words));
            ++cases;
        }
        const auto pm=decodeAmdPm(data,version);
        assert(!pm.error && pm.graniteRaw[288].value==static_cast<double>(0x7f800001u) && !pm.graniteRaw[288].error);
        assert(pm.graniteRaw[289].value==16777217.0 && pm.commonServiceWords.word294.rawWord==0x80000000u);
        const auto row=compareAmdGraniteHobPmTargetRow(hob,data,version,8);
        assert(!row.error && row.commonServiceWords.word288.rawWord==0x7f800001u);
        ++cases;
    }
}
void files() {
    const auto full=parseAmdPmCapture(fixture("r6-x870e-common-services.json"));
    assert(!full.error && full.commonServiceWords.word289.rawWord==16777217u);
    const auto summary=granitePmCommonWordsSummary(full.commonServiceWords);
    assert(summary.find("word 289 count 16777217")!=std::string::npos);
    const auto core=full.commonServiceComparison;
    const auto c=json(core.resultJson);
    assert(value(c.at("word_288"),"counter_at_boundary")==0 && c.at("word_289").at("ack_seen").text=="true");
    assert(c.at("word_294").at("mirror_bits").items.front().text=="1109917696" && value(c.at("word_294"),"pm_bits")==0);
    assert(parseAmdPmCapture(amdPmJson(full)).commonServiceComparison.resultJson==core.resultJson);
    const auto shortPm=parseAmdPmCapture(fixture("r6-x870e-common-prefix.json"));
    assert(shortPm.error==-EMSGSIZE && shortPm.commonServiceWords.word294.byteCount==2);
    assert(granitePmCommonWordsSummary(shortPm.commonServiceWords).find("cdab (2 of 4 bytes)")!=std::string::npos);
    const auto s=json(shortPm.commonServiceComparison.resultJson);
    assert(s.at("word_289").at("pending_read_rva").text=="0x3ce22");
    assert(s.at("word_294").at("matches_table").kind==Json::Null && shortPm.fields.empty());
    unsigned checked=0;
    for(const std::string text : {"{}", "{\"word_288\":{}}",
            "{\"word_289\":{\"before\":0,\"caller_flag\":256,\"ready\":[],\"busy\":[]}}",
            "{\"word_288\":{\"before\":0,\"latch\":0,\"events\":[{\"op\":\"clear\"}]}}",
            "{\"word_289\":{\"before\":0,\"caller_flag\":1,\"ready\":[-1],\"busy\":[]}}",
            "{\"word_294\":{\"before_bits\":0,\"before_mirror_bits\":[0,0]}}"}) {
        try { compareGranitePmCommonServices(json(text),{}); }
        catch(const std::invalid_argument &) { ++checked; }
    }
    assert(checked==6);
    cases+=8;
}
}

int main(int argc, char **argv) {
    if (argc == 2 && std::string(argv[1]) == "--common-batch") {
        std::string line;
        while (std::getline(std::cin,line)) {
            const auto record=json(line);
            auto pm=bytes(value(record,"c288"),value(record,"c289"),value(record,"w294"));
            const auto length = value(record,"length");
            capture_json::check(length <= 0x994, "Unexpected PM test length");
            pm.resize(length);
            const auto observed=decodeGranitePmCommonWords(pm);
            if (record.has("input"))
                std::cout << compareGranitePmCommonServices(record.at("input"),observed).resultJson << '\n';
            else std::cout << granitePmCommonWordsJson(observed) << '\n';
        }
        return 0;
    }
    assert(argc==1);
    counter288(); counter289(); value294(); prefixes(); files();
    std::cout << cases << " X870E R6 common PM cases\n";
    return 0;
}
