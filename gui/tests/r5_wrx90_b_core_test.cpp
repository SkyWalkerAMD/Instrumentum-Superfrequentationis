// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include <array>
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>

using namespace octool::core;
namespace {
unsigned cases = 0;

std::string capture(const char *action, const std::string &inputs, bool trx = false) {
    return std::string("{\"schema\":1,\"pci_vendor\":4130,\"board\":\"") + (trx ? "trx50" : "wrx90e") +
           "\",\"dmi_product\":\"" + (trx ? "Pro WS TRX50-SAGE WIFI" : "Pro WS WRX90E-SAGE SE") +
           "\",\"action\":\"" + action + "\",\"inputs\":" + inputs + "}";
}

BoardPanelResult decode(const std::string &input) {
    ++cases;
    return decodeBoardPanelCapture(input);
}

const BoardPanelField *find(const BoardPanelResult &result, const std::string &control, const char *label = nullptr) {
    for (const auto &field : result.fields)
        if (field.control == control && (!label || field.label == label)) return &field;
    return nullptr;
}

const BoardPanelField &field(const BoardPanelResult &result, const std::string &control, const char *label = nullptr) {
    const auto *found = find(result, control, label);
    assert(found);
    return *found;
}

std::string clockInputs(bool d2, const char *clk1, const char *clk0, bool sig1, bool sig0, unsigned selector,
                        const std::string &replies = R"({"before_clk1":77,"clk1":102.10005,"clk0":93.75})") {
    return std::string(R"({"original_os":"windows","responds_at_d2":)") + (d2 ? "true" : "false") +
        R"(,"edits":{"d1_5":")" + clk1 + R"(","d1_6":")" + clk0 +
        R"("},"accepts":{"clk1":false},"scratch0":")" + (sig1 ? "0x4d43ffff" : "0x4d420001") +
        R"(","scratch1":")" + (sig0 ? "0x42430001" : "0x4242ffff") + R"(","selector":)" +
        std::to_string(selector) + R"(,"clock_replies":)" + replies + "}";
}

void clockMatrix() {
    for (bool sig1 : {false,true}) for (bool sig0 : {false,true})
        for (unsigned selector : {0u,1u,2u}) for (const char *clk0 : {""," 96.5 "}) {
            const auto result = decode(capture("mb2-apply-bclk",clockInputs(true,"100.125",clk0,sig1,sig0,selector)));
            assert(!result.error && result.panel == "tr5_mb2");
            assert(field(result,"clk1_before").display == "77" && field(result,"clk1_setter").raw == "100.125");
            assert(field(result,"clk1_setter").display == "Rejected by simulation");
            assert((find(result,"scratch0_setter") != nullptr) == sig1);
            assert((find(result,"scratch1_setter","Scratch1 from CLK1") != nullptr) == (sig1 && selector != 1));
            assert((find(result,"scratch1_setter","Scratch1 from CLK0") != nullptr) == (*clk0 && sig0 && selector == 1));
            assert((find(result,"clk0_setter") != nullptr) == (*clk0 != 0));
            assert(field(result,"d1_5").display == "102.1" && field(result,"d1_6").display == "93.75");
            assert(result.panelTextEdits.size() == 2 && !find(result,"pushButton"));
        }
    for (bool d2 : {false,true}) for (const auto *entry : {"","bad","1,5","0","100.125"}) {
        const auto result = decode(capture("mb2-apply-bclk",clockInputs(d2,entry,"bad",true,true,1),true));
        assert(!result.error);
        assert(field(result,"clk1_setter").raw == (std::string(entry) == "100.125" ? "100.125" : "0"));
        assert(field(result,"d1_6").visible == d2);
        assert(result.panelTextEdits.size() == (d2 ? 2u : 1u));
        assert((find(result,"clk1_before") != nullptr) == d2);
        if (d2) assert(field(result,"clk0_setter").raw == "0");
        else assert(field(result,"d1_6").display == "bad" && !find(result,"clk0_setter"));
    }
}

void clockStops() {
    const char *samples[] = {"{}",R"({"before_clk1":1})",R"({"before_clk1":1,"clk1":3.5,"clk0":null})"};
    for (unsigned i = 0; i < 3; ++i) {
        const auto result = decode(capture("mb2-apply-bclk",clockInputs(true,"2","8",true,true,1,samples[i])));
        assert(!result.error && !result.detail.empty());
        assert((find(result,"clk1_setter") != nullptr) == (i != 0));
        assert(field(result,"d1_5").display == (i == 2 ? "3.5" : "2"));
        assert(field(result,"d1_6").display == "8");
    }
    const auto linuxCapture = capture("mb2-apply-bclk",R"({"original_os":"linux"})");
    const auto linux = decode(linuxCapture);
    assert(!linux.error && linux.fields.size() == 1 && linux.fields[0].display == "closeEvent");
    for (bool d2 : {false,true}) {
        const auto data = capture("mb2-apply-bclk",clockInputs(d2,"1","8",true,true,1));
        ++cases;
        const auto edit = simulateBoardPanelEdit(data,{{"d1_5","99.25"}});
        assert(!edit.error && field(edit,"clk1_setter").raw == "99.25");
        ++cases;
        assert((simulateBoardPanelEdit(data,{{"d1_6","100"}}).error == 0) == d2);
    }
    ++cases;
    assert(simulateBoardPanelEdit(linuxCapture,{{"d1_5","2"}}).error != 0);
    const auto alternate = decode(capture("mb2-apply-bclk",
        R"({"original_os":"windows","responds_at_d2":false,"edits":{"d1_5":"94"}})"));
    assert(!alternate.error && field(alternate,"clk1_setter").raw == "94" &&
           field(alternate,"d1_5").display == "94" && field(alternate,"d1_6").display == "Not captured");
    for (const char *key : {"scratch0","selector","scratch1"}) {
        auto sample = clockInputs(true,"100","99",true,true,1);
        const auto at = sample.find(std::string("\"")+key+"\":");
        const auto value = sample.find(':',at)+1;
        sample.replace(value,sample.find(',',value)-value,"null");
        const auto cut = decode(capture("mb2-apply-bclk",sample));
        assert(!cut.error && !cut.detail.empty() && find(cut,"clk1_setter") && !find(cut,"clk1_readback"));
        assert((find(cut,"clk0_setter") != nullptr) == (std::string(key) == "scratch1"));
        assert(field(cut,"d1_5").display == "100" && field(cut,"d1_6").display == "99");
    }
}

std::string enableInputs(bool checked, const std::string &gate, const std::string &extra = {},
                         const std::string &refused = "[89]") {
    return std::string(R"({"ec_selector0":[1,2,1,0,7],"enable_ec":{"58":66,"5c":167,"59":103,"5d":243},"edits":{},"checked":)") +
        (checked ? "true" : "false") + R"(,"reject_enable_writes":)" + refused + R"(,"enable_write_capture":)" + gate + extra + "}";
}

std::string gate(unsigned reg, unsigned stage, bool ready, int observedBusy = -1) {
    const int count = observedBusy >= 0 ? observedBusy : (ready ? 10000 : 8);
    return "{\"reg\":" + std::to_string(reg) + ",\"stage\":" + std::to_string(stage) +
        ",\"busy_replies\":" + std::to_string(count) + ",\"ready_status\":" + (ready ? "253}" : "null}");
}

void enableMatrix() {
    const std::array<unsigned,4> regs{{0x58,0x5c,0x59,0x5d}};
    const std::array<const char *,4> keys{{"58","5c","59","5d"}};
    const std::array<unsigned,4> initial{{66,167,103,243}};
    for (bool trx : {false,true}) for (bool checked : {false,true}) {
        const std::array<unsigned,4> write{{2,165,8,checked ? 251u : 243u}};
        for (unsigned where = checked ? 0 : 2; where < 4; ++where)
            for (unsigned stage = 0; stage < 6; ++stage) for (bool ready : {false,true}) {
                const auto result = decode(capture("first-apply",enableInputs(checked,gate(regs[where],stage,ready)),trx));
                assert(!result.error);
                assert((find(result,"checkBox","Pending Enable write") != nullptr) == !ready);
                assert((find(result,"pushButton","Write") != nullptr) == ready);
                assert((find(result,"label_8") != nullptr) == ready);
                unsigned outs = 0;
                for (const auto &f : result.fields) if (f.label == "Enable port output") ++outs;
                assert(outs == (ready ? 6u : stage));
                for (unsigned i = 0; i < 4; ++i) {
                    const bool changed = (checked || i>=2) && (ready || i<where) && regs[i]!=0x59;
                    assert(field(result,std::string("enable_bank2_")+keys[i]).display ==
                           std::to_string(changed ? write[i] : initial[i]));
                }
            }
    }
}

void enableBoundaries() {
    const auto unreached = decode(capture("first-apply",enableInputs(false,gate(0x58,0,false))));
    assert(unreached.error);
    const auto blockedRead = decode(capture("first-apply",enableInputs(true,gate(0x58,3,false),
            R"(,"enable_wait":{"phase":"apply","reg":92})")));
    assert(blockedRead.error);
    const auto blockedRefresh = decode(capture("first-apply",enableInputs(true,gate(0x58,3,false),
            R"(,"enable_wait":{"phase":"refresh","reg":93})")));
    assert(blockedRefresh.error);
    ++cases;
    Tr5FirstEdits change;
    change.checked = 0;
    const auto edited = simulateBoardFirstEdit(capture("first-apply",enableInputs(true,gate(0x58,3,false))),change);
    assert(!edited.error && find(edited,"pushButton") && find(edited,"checkBox","Enable write capture inactive"));
    const auto retained = decode(capture("first-apply",enableInputs(true,gate(0x5c,3,false),
            R"(,"full_refresh":{"responds_at_d2":false,"prior_display":{"d1_5":"before","d1_6":"hidden"}})")));
    assert(!retained.error && field(retained,"d1_5").display=="before" &&
           field(retained,"d1_6").display=="hidden" && !field(retained,"d1_6").visible);
    for (const char *invalid : {R"({"reg":87,"stage":0,"busy_replies":8,"ready_status":null})",
              R"({"reg":88,"stage":6,"busy_replies":8,"ready_status":null})",
              R"({"reg":88,"stage":1,"busy_replies":-1,"ready_status":null})",
              R"({"reg":88,"stage":1,"busy_replies":8,"busy_status":1,"ready_status":null})",
              R"({"reg":88,"stage":1,"busy_replies":8,"ready_status":2})"}) {
        assert(decode(capture("first-apply",enableInputs(true,invalid))).error != 0);
    }
}

using capture_json::Json;

void compareEnable(const Json &row, unsigned reg, unsigned stage, const std::string &refused) {
    const bool ready = row.at("notice").text == "true";
    const bool checked = row.at("widget_checked_request").text == "true";
    const int observedBusy = ready ? static_cast<int>(capture_json::uint(row.at("busy_replies"),10000)) :
                                     static_cast<int>(capture_json::uint(row.at("target_polls"),10000));
    const auto result = decode(capture("first-apply",enableInputs(checked,gate(reg,stage,ready,observedBusy),{},refused)));
    assert(!result.error && (find(result,"pushButton") != nullptr) == ready);
    for (const auto &entry : row.at("bank2").members)
        assert(field(result,"enable_bank2_"+entry.first.substr(2)).display == entry.second.text);
    std::size_t writes=0, ports=0;
    const auto &expected=row.at("writes").items;
    const auto &prefix=row.at("pending_wire_prefix").items;
    for(const auto &f : result.fields) {
        if (f.control=="checkBox" && f.label=="EC write") {
            assert(writes<expected.size());
            const auto &parts=expected[writes++].items;
            assert(std::stoul(f.raw.substr(f.raw.find("reg=")+4),nullptr,16)==capture_json::uint(parts[0],255));
            assert(std::stoul(f.raw.substr(f.raw.rfind('=')+1),nullptr,16)==capture_json::uint(parts[1],255));
            assert((f.display=="Accepted by simulation")==(parts[2].text=="true"));
        }
        if (!ready && f.label=="Enable port output") {
            assert(ports<prefix.size());
            const auto &pair=prefix[ports++].items;
            assert(std::stoul(f.raw,nullptr,16)==capture_json::uint(pair[0],255));
            assert(std::stoul(f.display,nullptr,16)==capture_json::uint(pair[1],255));
        }
    }
    assert(writes==expected.size() && ports==prefix.size());
}

void compareOriginal(const char *path) {
    std::ifstream source(path,std::ios::binary);
    assert(source);
    const std::string data((std::istreambuf_iterator<char>(source)),std::istreambuf_iterator<char>());
    const auto report=capture_json::Parser(data,1024*1024,65536).parse();
    for(const auto &row : report.at("enable_linux_pe_pairs").items) {
        assert(row.at("linux_equals_windows").text=="true");
        std::string refused="[";
        for(const auto &val : row.at("rejected").items) {
            if(refused.size()>1) refused+=",";
            refused+=val.text;
        }
        const bool noWait=row.at("register").kind==Json::Null;
        compareEnable(row,noWait?0x5du:capture_json::uint(row.at("register"),255),
                      noWait?5u:capture_json::uint(row.at("gate"),5),refused+"]");
    }
    compareEnable(report.at("pe_status_read_failed_buffer_unchanged"),0x5c,0,"[]");
    for(const auto &row : report.at("windows_apply_bclk").items) {
        const bool d2=row.at("d2").text=="true";
        const bool sig1=(std::stoul(row.at("signature1").text,nullptr,16)>>16)==0x4d43;
        const bool sig0=(std::stoul(row.at("signature0").text,nullptr,16)>>16)==0x4243;
        const auto inputs=clockInputs(d2,row.at("clk1_text").text.c_str(),row.at("clk0_text").text.c_str(),
                                      sig1,sig0,capture_json::uint(row.at("selector"),UINT32_MAX),
                                      d2?R"({"before_clk1":77,"clk1":102.10005,"clk0":93.75})":R"({"clk1":101.125})");
        const auto result=decode(capture("mb2-apply-bclk",inputs));
        assert(!result.error && field(result,"d1_5").display==row.at("display").items[0].text &&
               field(result,"d1_6").display==row.at("display").items[1].text);
        const std::map<std::string,std::string> labels{
            {"write1","FD1 setter"},{"alternate_write1","Alternate CLK1 setter"},{"write0","FD0 setter"},
            {"side_effect_a","Scratch0 from CLK1"}};
        std::vector<std::pair<std::string,double>> expected,actual;
        for(const auto &event : row.at("events").items) {
            const auto &op=event.items[0].text;
            const auto it=labels.find(op);
            if(it!=labels.end() || op=="side_effect_b")
                expected.push_back({it!=labels.end()?it->second:"Scratch1",std::stod(event.items[1].text)});
        }
        for(const auto &f : result.fields) if(f.control.find("_setter")!=std::string::npos)
            actual.push_back({f.control=="scratch1_setter"?"Scratch1":f.label,std::stod(f.raw)});
        assert(actual==expected);
    }
    assert(report.at("linux_dispatch").items[0].at("dispatch").text ==
           field(decode(capture("mb2-apply-bclk",R"({"original_os":"linux"})")),"qt_metacall").display);
}
}

int main(int argc, char **argv) {
    clockMatrix();
    clockStops();
    enableMatrix();
    enableBoundaries();
    std::cout << cases << " WRX90E B simulated panel captures passed\n";
    if(argc==2) {
        const auto independentCases=cases;
        compareOriginal(argv[1]);
        std::cout << cases-independentCases << " archived original scenarios matched\n";
    }
    return EXIT_SUCCESS;
}
