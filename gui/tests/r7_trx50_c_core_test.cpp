// SPDX-License-Identifier: GPL-2.0-only
#include "../core/board_panel.h"
#include "../core/bounded_json.h"
#include "../core/r7_trx50_c.h"
#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {
using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
using Trace = std::vector<std::vector<std::string>>;
const std::array<std::string,8> edits{{"lineEdit_8","lineEdit_9","lineEdit_10","lineEdit_11",
                                        "lineEdit_13","lineEdit_14","lineEdit_15","lineEdit_18"}};
const std::array<std::string,8> arguments{{"2","3","110","120","7","130","5","140"}};
const std::array<std::string,8> labels{{"label_20","label_21","label_22","label_23",
                                         "label_27","label_30","label_32","label_37"}};
const std::array<std::size_t,4> ocp{{2,3,5,7}};

void require(bool ok, const std::string &why) {
    if (!ok) throw std::runtime_error(why);
}
Json parse(const std::string &s) { return capture_json::Parser(s).parse(); }
Json stringValue(const std::string &s) { Json v; v.kind = Json::String; v.text = s; return v; }
bool starts(const std::string &s, const std::string &prefix) { return s.compare(0, prefix.size(), prefix) == 0; }
std::string readFile(const char *name) {
    std::ifstream file(name, std::ios::binary);
    require(file.good(), std::string("Cannot open ") + name);
    return std::string(std::istreambuf_iterator<char>(file), {});
}
const BoardPanelField &field(const BoardPanelResult &out, const std::string &id) {
    const auto found = std::find_if(out.fields.begin(), out.fields.end(), [&](const BoardPanelField &f) { return f.control == id; });
    require(found != out.fields.end(), "Missing " + id);
    return *found;
}

Json capture(bool windows, bool sixc, bool d2, unsigned mask = 255) {
    Json in = parse(R"({"clock_readbacks":[101.5,99.25],"enable_byte":168,
        "readbacks":{"local-A.ll1":2,"local-A.ll2":3,"local-B.ll1":7,"local-B.ll2":4,"primary.ocp1":211,
        "primary.ocp2":222,"secondary.ocp1":233,"secondary.ocp2":244,"secondary.ll2":6,"auxiliary.ll2":5,
        "auxiliary.ocp2":255,"third.ll":8,"third.ocp1":266},
        "upper_display_mv":{"vcore0":1000,"vsoc":1000,"vddio":1000,"pll":1800,"vcore1":1000,"mc":1000,
        "c1v0":1000,"core0_offset":0,"soc_offset":0,"secondary_offset2":15,"third_offset2":25,"secondary_offset":35},
        "prior_display":{"d1_5":"previous","d1_6":"previous","checkBox":false,"label_48":"old cell","label_49":"old caption"},
        "edits":{}})");
    in.members["source"] = stringValue(windows ? "windows" : "linux");
    in.members["probe_6c"] = parse(sixc ? "true" : "false");
    in.members["responds_at_d2"] = parse(d2 ? "true" : "false");
    if (windows) {
        in.members["root_device_id"] = parse("5284");
        in.members["tr5_menu_flag"] = parse("false");
    } else {
        in.members["tr5_bdf"] = parse("262");
        in.members["shimada"] = parse("false");
    }
    for (std::size_t n = 0; n < edits.size(); ++n) {
        if ((mask & (1u << n)) != 0) in.members.at("edits").members[edits[n]] = stringValue(arguments[n]);
        in.members.at("prior_display").members[labels[n]] = stringValue("previous");
    }
    return in;
}

BoardPanelResult decode(const Json &in, bool apply = true, const Edits *overrides = nullptr,
                        const std::string &dmi = "Pro WS trx50-SAGE WIFI", std::uint16_t vendor = 0x1022) {
    BoardPanelResult out;
    out.board = "tr5";
    out.action = apply ? "fallback-vrm-feedback" : "fallback-vrm-refresh";
    out.pciVendor = vendor;
    out.dmiProduct = dmi;
    decodeR7Trx50C(in, out, overrides);
    require(out.panel == "tr5_mb", "wrong panel");
    return out;
}

// Project the public events onto the original replay's Qt and typed controller
// observation boundaries. Internal typed child callbacks have their own check.
Trace trace(const BoardPanelResult &out) {
    Trace events;
    std::string localA, localB;
    for (const auto &f : out.fields) {
        const auto &id = f.control;
        if (id == "apply_local_A" || id == "refresh_local_A") {
            if (id == "apply_local_A") events.push_back({"apply"});
            localA = std::to_string(std::stoul(f.display, nullptr, 16));
        } else if (id == "apply_local_B" || id == "refresh_local_B") {
            localB = std::to_string(std::stoul(f.display, nullptr, 16));
        } else if (starts(id,"gate_")) events.push_back({"gate",f.raw});
        else if (starts(id,"convert_")) events.push_back({"convert",id.substr(8),f.raw,f.display});
        else if (starts(id,"request_") || starts(id,"read_")) {
            const std::string local = starts(f.raw,"local-A.") ? localA : (starts(f.raw,"local-B.") ? localB : "null");
            if (starts(id,"read_")) events.push_back({"read",f.raw,f.display,local});
            else events.push_back({"request",id.substr(8),f.raw,f.display,local});
        } else if (starts(id,"followup_")) events.push_back({"parent-follow-up",id.substr(9),f.raw});
        else if (id == "messageBox") events.push_back({"modal",f.label,f.display});
        else if (id == "refresh") events.push_back({"refresh",f.raw});
        else if (starts(id,"publication_")) events.push_back({"publish",f.raw,f.display});
    }
    return events;
}

std::vector<std::vector<std::string>> select(const Trace &events, const std::string &tag) {
    Trace selected;
    for (const auto &event : events) if (event[0] == tag) selected.push_back(event);
    return selected;
}

std::array<std::string,8> readers(bool windows, bool sixc) {
    return {{"local-A.ll1", sixc ? "auxiliary.ll2" : "local-A.ll2", "primary.ocp1",
             sixc ? "auxiliary.ocp2" : "primary.ocp2", "local-B.ll1", "secondary.ocp1",
             sixc ? "third.ll" : (windows ? "local-B.ll2" : "secondary.ll2"),
             sixc ? "third.ocp1" : "secondary.ocp2"}};
}

unsigned maskCases() {
    unsigned count = 0;
    for (bool windows : {false,true}) for (bool sixc : {false,true}) for (unsigned mask = 0; mask < 256; ++mask) {
        if (!sixc && (mask & 64u) && !(mask & 16u)) continue;
        const bool d2 = (mask & 1u) != 0;
        const auto in = capture(windows, sixc, d2, mask);
        const auto out = decode(in);
        const auto events = trace(out);
        const auto sources = readers(windows,sixc);
        const auto gates = select(events,"gate"), requests = select(events,"request"), conversions = select(events,"convert");
        require(out.panelTextEdits.size() == 8 && gates.size() == 8 && out.detail == "returned", "complete eight edits");
        std::size_t active = 0;
        for (std::size_t i = 0; i < 8; ++i) {
            const bool populated = (mask & (1u << i)) != 0;
            require(gates[i][1] == edits[i] && out.panelTextEdits[i].control == edits[i] &&
                    out.panelTextEdits[i].value == (populated ? arguments[i] : ""), "gate, layout or retained edit");
            if (!populated) continue;
            const auto source = (i == 6 && !sixc) ? 4u : i;
            require(conversions.at(active) == Trace::value_type({"convert",edits[i],edits[source],arguments[source]}),
                    "gate and converted source differ");
            const auto &request = requests.at(active++);
            require(request[1] == edits[i] && request[2] == (i == 6 && !sixc ? "local-B.ll2" : sources[i]) &&
                    request[3] == arguments[source], "typed request");
        }
        require(active == requests.size() && active == conversions.size(), "request count");
        const auto reads = select(events,"read");
        const unsigned order[] = {0,1,3,6,7,2,4,5};
        require(reads.size() == 8, "eight feedback reads");
        for (std::size_t i = 0; i < 8; ++i) require(reads[i][1] == sources[order[i]], "sample order");
        const auto pubs = select(events,"publish");
        require(pubs.size() == 23 && pubs[0][1] == "d1_5" && pubs[1][1] == "d1_6" &&
                pubs[12] == Trace::value_type({"publish","label_47",sixc ? "25" : "15"}) &&
                pubs[13] == Trace::value_type({"publish",windows ? "label_47" : "label_49","35"}), "offset setter order");
        require(&field(out,"publication_1") < &field(out,"read_label_20") &&
                &field(out,"read_label_30") < &field(out,"publication_2"), "read before first QLabel setter");
        require(field(out,"label_32").raw == sources[6] && field(out,"label_32").display == (sixc ? "8" : (windows ? "4" : "6")),
                "VDDIO LL readback");
        require(field(out,"label_45").visible == d2 && field(out,"d1_6").visible == d2 && field(out,"d1_6").display == "99.25",
                "hidden clock readback");
        require(field(out,"label_48").display == "old cell" && field(out,"label_49").display == (windows ? "old caption" : "35"),
                "offset value and caption");
        require(&field(out,"messageBox") < &field(out,"refresh") && field(out,"checkBox").display == "true", "modal and enable");
        if (windows) {
            for (unsigned i : {2u,5u}) if (mask & (1u << i)) {
                const auto *callback = &field(out,"followup_" + edits[i]);
                require(callback == &field(out,"request_" + edits[i]) + 1 && callback->display == "0x781" &&
                        (callback + 1)->display == "+0xa8" && (callback + 2)->display == "+0xb0", "normal parent callbacks");
            }
        } else require(select(events,"parent-follow-up").empty(), "Linux follow-up");
        ++count;
    }
    return count;
}

unsigned subsetsAndRefresh() {
    unsigned count = 0;
    for (bool windows : {false,true}) for (bool sixc : {false,true}) {
        const auto sources = readers(windows,sixc);
        for (unsigned mask = 0; mask < 16; ++mask) {
            auto in = capture(windows,sixc,true);
            Json accepted = parse("[]");
            for (std::size_t bit = 0; bit < 4; ++bit) if (mask & (1u << bit)) accepted.items.push_back(stringValue(edits[ocp[bit]]));
            in.members["mock_accepts_ocp"] = accepted;
            const auto out = decode(in);
            for (std::size_t bit = 0; bit < 4; ++bit) {
                const auto index = ocp[bit];
                const auto expected = mask & (1u << bit) ? arguments[index] : in.at("readbacks").at(sources[index].c_str()).text;
                require(field(out,labels[index]).display == expected, "independently accepted OCP subset");
            }
            ++count;
        }
        for (bool d2 : {false,true}) {
            auto in = capture(windows,sixc,d2);
            in.members["enable_byte"] = parse("160");
            in.members.at("readbacks").members["primary.ocp1"] = parse("221");
            const auto out = decode(in,false);
            require(out.panelTextEdits.empty() && field(out,"lineEdit_10").display == "110" &&
                    out.firstEnableReadback == 0 && field(out,"label_22").display == "221", "refresh samples and retained edits");
            const auto events = trace(out);
            require(events.front() == Trace::value_type({"refresh","explicit"}) && select(events,"modal").empty() &&
                    select(events,"request").empty() && select(events,"gate").empty(), "explicit slot 0");
            ++count;
        }
    }
    return count;
}

unsigned checkpoints() {
    unsigned count = 0;
    const std::array<std::string,5> stops{{"before-request:lineEdit_14","modal-open","before-read:secondary.ocp1",
                                            "before-publish:label_23","before-enable"}};
    const std::array<unsigned,5> sizes{{0,0,2,19,22}};
    for (bool windows : {false,true}) for (bool sixc : {false,true}) for (bool d2 : {false,true})
        for (std::size_t point = 0; point < stops.size(); ++point) {
            auto in = capture(windows,sixc,d2);
            in.members["checkpoint"] = stringValue(stops[point]);
            in.members.erase("enable_byte");
            if (point < 3) in.members.erase("upper_display_mv");
            if (point == 2) in.members.at("readbacks").members.erase("secondary.ocp1");
            if (point < 2) { in.members.erase("readbacks"); in.members.erase("clock_readbacks"); }
            const auto out = decode(in);
            const auto events = trace(out);
            require(select(events,"publish").size() == sizes[point] && out.detail == "observed " + stops[point] &&
                    field(out,"checkBox").raw == "previous" && field(out,"checkBox").display == "false", "checkpoint publication prefix");
            require(field(out,"d1_6").display == (point < 2 ? "previous" : "99.25") && field(out,"d1_6").visible == d2,
                    "clock prefix");
            require(field(out,"label_20").display == (point < 3 ? "previous" : "2") &&
                    field(out,"label_23").display == (point < 4 ? "previous" : (sixc ? "255" : "222")), "mixed QLabel prefix");
            if (point == 0) require(events.back()[0] == "convert" && events.back()[1] == "lineEdit_14", "pre-request stop");
            if (point == 1) require(events.back() == Trace::value_type({"modal","Write","Applied!"}), "open modal stop");
            if (point == 2) require(select(events,"read").size() == 7, "last getter still missing");
            ++count;
        }
    return count;
}

template<typename F> void rejects(F f) {
    try { f(); } catch (const std::invalid_argument &) { return; }
    throw std::runtime_error("Capture should be rejected");
}

unsigned validations() {
    unsigned count = 0;
    using Cases = std::vector<std::pair<std::string,std::string>>;
    for (const auto &case_ : Cases{{"probe_6c","1"},{"responds_at_d2","null"},{"readbacks","{}"},
        {"source","\"other\""},{"root_device_id","65536"},{"tr5_menu_flag","\"word\""},{"tr5_bdf","262"},
        {"edits","{\"lineEdit_20\":\"1\"}"},{"prior_display","{\"label_7\":\"old\"}"},{"prior_display","{\"checkBox\":1}"},
        {"clock_readbacks","[1]"},{"clock_readbacks","[100,1e400]"},{"clock_readbacks","[100,-1]"},
        {"upper_display_mv","[]"},{"upper_display_mv","{\"third_offset2\":\"untyped\"}"},
        {"readbacks","{\"local-A.ll1\":1.5}"},{"readbacks","{\"primary.ocp3\":7}"},{"readbacks","{\"primary.ocp1\":2147483648}"},
        {"enable_byte","256"},{"checkpoint","\"after-write\""},{"mock_return_status","2"},
        {"mock_accepts_ocp","[\"lineEdit_15\"]"},{"unknown","{}"}}) {
        auto in = capture(true,false,false);
        in.members[case_.first] = parse(case_.second);
        rejects([&] { decode(in); }); ++count;
    }
    auto in = capture(true,false,true);
    for (const auto &edit : std::vector<Edits>{{{"lineEdit_13",""}},{{"lineEdit_10","65536"}},{{"lineEdit_8","9"}},
             {{"lineEdit_8","0"}},{{"lineEdit_14","-1"}},{{"lineEdit_10","1.5"}},{{"lineEdit_19","1"}}}) {
        rejects([&] { decode(in,true,&edit); }); ++count;
    }
    rejects([&] { decode(in,true,nullptr,"Pro WS TRX50-SAGE WIFI"); }); ++count;
    rejects([&] { decode(in,true,nullptr,"fallback",0x8086); }); ++count;
    const Edits override{{"lineEdit_10","130"}};
    rejects([&] { decode(in,false,&override); }); ++count;
    in.members["mock_accepts_ocp"] = parse(R"(["lineEdit_10","lineEdit_10"])");
    rejects([&] { decode(in); }); ++count;
    in.members.erase("mock_accepts_ocp");
    in.members["checkpoint"] = stringValue("modal-open");
    rejects([&] { decode(in,false); }); ++count;
    in.members["checkpoint"] = stringValue("before-request:lineEdit_14");
    const Edits cleared{{"lineEdit_14",""}};
    rejects([&] { decode(in,true,&cleared); }); ++count;
    in = capture(false,false,true);
    in.members["tr5_bdf"] = parse("-1");
    rejects([&] { decode(in); }); ++count;
    in = capture(true,true,true);
    in.members["root_device_id"] = parse("0");
    rejects([&] { decode(in); }); ++count;
    in.members["tr5_menu_flag"] = parse("\"0x00000001\"");
    require(decode(in,true,nullptr,"fallback",0x1002).detail == "returned", "Windows nonzero menu DWORD");
    in = capture(false,true,true);
    in.members["tr5_bdf"] = parse("-1"); in.members["shimada"] = parse("true");
    require(decode(in).detail == "returned", "Linux Shimada fallback");
    return count;
}

Trace originalTrace(const Json &array) {
    Trace result;
    for (const auto &event : array.items) {
        result.emplace_back();
        for (const auto &x : event.items) result.back().push_back(x.text);
    }
    return result;
}

unsigned originalReport(const char *path) {
    const auto contents = readFile(path);
    const auto report = capture_json::Parser(contents, 512 * 1024, 65536).parse();
    unsigned count = 0;
    for (bool windows : {false,true}) {
        const auto &edition = report.at("editions").at(windows ? "pe" : "elf");
        for (const auto &witness : edition.at("all_eight").items) {
            const bool sixc = witness.at("sixc").text == "true", d2 = witness.at("d2").text == "true";
            auto in = capture(windows,sixc,d2);
            in.members["edits"] = witness.at("edits");
            in.members["readbacks"] = report.at("readback_inputs");
            const auto out = decode(in);
            require(trace(out) == originalTrace(witness.at("trace")), "entire original Apply/refresh trace");
            for (const auto &item : witness.at("readback").members)
                require(field(out,item.first).display == item.second.text, "original final display");
            ++count;
            in.members["mock_return_status"] = parse("0");
            const auto zero = decode(in);
            require(trace(zero) == originalTrace(witness.at("trace")) && field(zero,"return_lineEdit_10").display == "0",
                    "original zero-status button witness");
            if (windows) require(field(zero,"return_parent_lineEdit_10").display == "0", "Windows follow-up return");
            ++count;
        }
        for (const auto &witness : edition.at("checkpoints").items) {
            auto in = capture(windows,witness.at("sixc").text == "true",witness.at("d2").text == "true");
            in.members["checkpoint"] = witness.at("point");
            const auto out = decode(in);
            for (const auto &item : witness.at("state").members) {
                const auto &observed = field(out,item.first);
                if (item.first == "checkBox" && item.second.text == "previous") require(observed.raw == "previous", "previous checkbox");
                else require(observed.display == item.second.text, "original checkpoint " + item.first);
            }
            ++count;
        }
        for (const auto &witness : edition.at("mock_ocp_subsets").items) {
            auto in = capture(windows,witness.at("sixc").text == "true",true);
            in.members["mock_accepts_ocp"] = witness.at("mock_accepts");
            const auto out = decode(in);
            for (std::size_t bit = 0; bit < 4; ++bit)
                require(field(out,labels[ocp[bit]]).display == witness.at("ocp_values_in_layout_order").items.at(bit).text,
                        "original OCP readback");
            ++count;
        }
        for (const auto &witness : edition.at("formatted_decimal_inputs").items) {
            auto in = capture(windows,witness.at("sixc").text == "true",true);
            in.members["edits"] = witness.at("edits");
            const auto got = select(trace(decode(in)),"convert");
            std::size_t index = 0;
            for (const auto &expected : originalTrace(witness.at("original_qstring_results"))) {
                const auto &actual = got.at(index++);
                require(actual.size() == expected.size() + 1 && std::equal(expected.begin(),expected.end(),actual.begin()+1),
                        "original QString conversion");
            }
            require(index == 8, "all formatted inputs checked");
            ++count;
        }
        for (const auto &witness : edition.at("explicit_refresh").items) {
            auto in = capture(windows,witness.at("sixc").text == "true",witness.at("d2").text == "true");
            in.members["enable_byte"] = parse("160");
            for (auto &item : in.members["readbacks"].members)
                if (item.first.find("ocp") != std::string::npos) item.second = parse(std::to_string(std::stoi(item.second.text)+10));
            const auto out = decode(in,false);
            for (const auto &item : witness.at("readback").members)
                require(field(out,item.first).display == item.second.text,"original explicit refresh");
            ++count;
        }
    }
    return count;
}

unsigned publicFixtures(char **files) {
    const auto win = readFile(files[0]), linuxApply = readFile(files[1]), refresh = readFile(files[2]), partial = readFile(files[3]);
    const auto first = decodeBoardPanelCapture(win), second = decodeBoardPanelCapture(linuxApply);
    const auto third = decodeBoardPanelCapture(refresh), fourth = decodeBoardPanelCapture(partial);
    require(!first.error && !second.error && !third.error && !fourth.error, "public capture load");
    require(field(first,"label_32").display == "4" && first.panelTextEdits.size() == 8, "Windows fixture");
    require(field(second,"label_22").display == "110" && field(second,"label_37").display == "140" &&
            field(second,"label_23").display == "255", "Linux OCP subset");
    require(third.panelTextEdits.empty() && field(third,"label_22").display == "221" && !third.firstEnableReadback, "read-only fixture");
    require(field(fourth,"label_23").display == "102" && field(fourth,"label_32").display == "6", "partial fixture");
    const auto edited = simulateBoardPanelEdit(win,{{"lineEdit_13","  +003 "}});
    require(!edited.error && field(edited,"request_lineEdit_15").display == "3" &&
            field(edited,"label_32").display == "4", "public partial edit");
    const auto refused = simulateBoardPanelEdit(refresh,{{"lineEdit_10","125"}});
    require(refused.error && refused.fields.empty() && refused.panelTextEdits.empty(), "public read-only edit rejection");
    return 6;
}
}

int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "--original-report") {
        std::cout << originalReport(argv[2]) << " original TR5 feedback witnesses matched\n";
    } else if (argc == 6 && std::string(argv[1]) == "--public-fixtures") {
        std::cout << publicFixtures(argv + 2) << " public TR5 feedback load/edit cases matched\n";
    } else {
        require(argc == 1,"Unexpected TR5 feedback test arguments");
        const auto masks = maskCases(), subsets = subsetsAndRefresh(), stops = checkpoints(), invalid = validations();
        std::cout << masks << " masks, " << subsets << " OCP subsets/refresh, " << stops << " checkpoints, "
                  << invalid << " invalid inputs rejected; 2 alternate menu routes matched\n";
    }
}
