// SPDX-License-Identifier: GPL-2.0-only
#include "../core/board_panel.h"
#include "../core/bounded_json.h"
#include "../core/r7_trx50_a.h"
#include <algorithm>
#include <array>
#include <iostream>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;

void require(bool match) {
    if (!match) throw std::runtime_error("TR5 rail comparison failed");
}

Json parse(const std::string &json) { return capture_json::Parser(json).parse(); }

Json capture(bool present = true) {
    auto data = parse(R"({"source":"linux","tr5_bdf":262,"shimada":false,"probe_6c":true,
        "clock_readbacks":[102,100],"standalone":{"soc_word":257,"soc_offset_word":2,"mc_word":346},
        "third":{"vddio_cd":[165,90,211,160],"misc_offset_word":65534}})");
    if (!present) {
        data.members["probe_6c"] = parse("false");
        data.members.erase("third");
        data.members["standalone"] = parse(R"({"mc_word":346})");
        data.members["parents_mv"] = parse(R"({"vsoc":1051,"soc_offset":17,"vddio":1175,"misc_offset":-11})");
    }
    return data;
}

BoardPanelResult decode(const Json &in, bool apply = false, const Edits *edits = nullptr,
                        const std::string &dmi = "Pro WS trx50-SAGE WIFI", std::uint16_t vendor = 0x1022) {
    BoardPanelResult result;
    result.board = "tr5";
    result.action = apply ? "fallback-rail-apply" : "fallback-rail-refresh";
    result.pciVendor = vendor;
    result.dmiProduct = dmi;
    decodeR7Trx50A(in, result, edits);
    return result;
}

const BoardPanelField &field(const BoardPanelResult &out, const char *name) {
    const auto found = std::find_if(out.fields.begin(), out.fields.end(),
        [&](const BoardPanelField &f) { return f.control == name; });
    require(found != out.fields.end());
    return *found;
}

std::size_t count(const BoardPanelResult &out, const std::string &prefix) {
    return static_cast<std::size_t>(std::count_if(out.fields.begin(), out.fields.end(),
        [&](const BoardPanelField &f) { return f.control.compare(0, prefix.size(), prefix) == 0; }));
}

void voltages(const BoardPanelResult &out, int soc, int io, int mc, int socOffset, int miscOffset) {
    const std::array<const char *, 5> names{{"label_9","label_10","label_14","label_42","label_47"}};
    const std::array<int, 5> mv{{soc, io, mc, socOffset, miscOffset}};
    const BoardPanelField *previous = &field(out, "d1_6");
    for (unsigned i = 0; i < names.size(); ++i) {
        const auto &row = field(out, names[i]);
        require(previous < &row && row.display == std::to_string(mv[i]));
        previous = &row;
    }
    require(out.panel == "tr5_mb" && field(out, "label_15").display == "MV" && out.detail == "returned");
}

unsigned routes() {
    unsigned cases = 0;
    for (unsigned selector : {0u, 1u, 2u, 257u, 0xffffffffu}) {
        for (bool present : {false, true}) {
            auto in = capture(present);
            in.members["backend_selector"] = parse(std::to_string(selector));
            const auto out = decode(in);
            require(field(out, "rail_backend").display == (selector == 1 ? "SmbusExecute" : "register"));
            require(count(out, "rail_amd_") == (present ? 6u : 2u) && count(out, "rail_third_") == (present ? 6u : 0u));
            require(field(out, "rail_amd_0").raw == (selector == 1 ? "SmbusExecute page=0 id=5 bytes=1" : "register page=0"));
            require(field(out, "rail_amd_1").raw == (selector == 1 ? (present ? "SmbusExecute page=0 id=6 bytes=2" :
                    "SmbusExecute page=1 id=6 bytes=2") : (present ? "register page=0" : "register page=1")));
            voltages(out, present ? 1003 : 1051, present ? 1300 : 1175, 1351, 0, present ? -3 : -11);
            ++cases;
        }
    }
    for (int mv : {750, 751, 2299, 2300})
        for (int offset : {-17, 0, 17}) {
            auto in = capture(false);
            in.members.at("parents_mv").members["vsoc"] = parse(std::to_string(mv));
            in.members.at("parents_mv").members["soc_offset"] = parse(std::to_string(offset));
            const bool show = (mv > 750 && mv < 2300) || offset == 0;
            voltages(decode(in), show ? mv : 0, 1175, 1351, show ? 0 : offset, -11);
            ++cases;
        }
    for (bool present : {false, true}) {
        auto in = capture(present);
        in.members["probe_d2"] = parse("false");
        const auto out = decode(in);
        require(field(out, "d1_5").visible && !field(out, "d1_6").visible && field(out, "d1_6").display == "100");
        ++cases;
    }
    return cases;
}

unsigned conversions() {
    unsigned cases = 0;
    for (int v : {0, 192, 193, 256, 588, 589, 65535})
        for (int offset : {0, 2, 32767, 32768, 65534, 65535})
            for (unsigned payload : {0xa000u, 0xf001u, 0xa0d3u, 0xffffu}) {
                auto in = capture();
                auto &words = in.members.at("standalone").members;
                words["soc_word"] = parse(std::to_string(v));
                words["soc_offset_word"] = parse(std::to_string(offset));
                auto &third = in.members.at("third").members;
                third["misc_offset_word"] = words.at("soc_offset_word");
                third["vddio_cd"] = parse("[7,11," + std::to_string(payload % 256) + "," + std::to_string(payload / 256) + "]");
                const int mv = static_cast<int>(v * 3.90625);
                const int signedValue = offset >= 32768 ? offset - 65535 : offset;
                const int signedMv = static_cast<int>(signedValue * 3.90625);
                const bool show = (mv > 750 && mv < 2300) || signedMv == 0;
                const int code = static_cast<int>(payload % 4096);
                const auto out = decode(in);
                voltages(out, show ? mv : 0, code ? code * 5 + 245 : 0, 1351, show ? 0 : signedMv, signedMv);
                require(field(out, "label_10").raw == std::to_string(payload));
                ++cases;
            }
    return cases;
}

unsigned editsAndWaits() {
    unsigned cases = 0;
    for (int soc : {800, 950, 1001, 1249, 1500})
        for (int mc : {800, 1000, 1301, 1500}) {
            auto in = capture();
            in.members["backend_selector"] = parse("1");
            in.members["edits"] = parse(R"({"lineEdit_2":"950","lineEdit_7":"1000"})");
            const Edits edits{{"lineEdit_2",std::to_string(soc)}, {"lineEdit_7",std::to_string(mc)}};
            const auto out = decode(in, true, &edits);
            const int socWord = static_cast<int>(soc / 3.90625), mcWord = static_cast<int>(mc / 3.90625);
            voltages(out, static_cast<int>(socWord * 3.90625), 1300, static_cast<int>(mcWord * 3.90625), 0, -3);
            require(out.panelTextEdits.size() == 2 && count(out, "rail_amd_") == 10);
            require(field(out, "rail_amd_1").raw == "SmbusExecute page=0 id=7 bytes=2");
            require(field(out, "label_9").raw == std::to_string(socWord) && field(out, "label_14").raw == std::to_string(mcWord));
            require(&field(out, "rail_amd_3") < &field(out, "rail_notice") && &field(out, "rail_notice") < &field(out, "d1_5"));
            ++cases;
        }
    for (const std::string stop : {"vsoc", "soc_offset", "mc"})
        for (bool apply : {false, true}) {
            auto in = capture();
            in.members["pending_read"] = parse("\"" + stop + "\"");
            in.members["prior_display"] = parse(R"({"label_14":"old MC","label_47":"old Misc"})");
            in.members.erase("third");
            if (apply) in.members["edits"] = parse(R"({"lineEdit_2":"1001","lineEdit_7":"1301"})");
            const auto out = decode(in, apply);
            const unsigned reads = stop == "vsoc" ? 1u : stop == "soc_offset" ? 3u : 5u;
            require(count(out, "rail_amd_") == reads + (apply ? 4u : 0u) && count(out, "rail_third_") == 0);
            require(field(out, "d1_5").display == "102" && field(out, "d1_6").display == "100");
            require(field(out, "label_9").display == "Previous value not captured" && field(out, "label_42").raw.empty());
            require(field(out, "label_14").display == "old MC" && field(out, "label_47").display == "old Misc");
            require(out.detail == "pending " + stop && field(out, "rail_status").raw == stop);
            ++cases;
        }
    auto in = capture();
    in.members["edits"] = parse("{}");
    auto out = decode(in, true);
    require(count(out, "rail_amd_") == 6 && field(out, "rail_notice").display == "Applied!");
    return cases + 1;
}

template <class F> void reject(F operation) {
    try { operation(); } catch (const std::invalid_argument &) { return; }
    throw std::runtime_error("TR5 rail capture should have been rejected");
}

unsigned rejects() {
    unsigned cases = 0;
    for (const auto &entry : std::map<std::string,std::string>{
             {"source","\"windows\""}, {"shimada","2"}, {"tr5_bdf","-1"}, {"probe_6c","1"}, {"backend_selector","4294967296"},
             {"standalone","{\"soc_word\":65536}"}, {"parents_mv","{}"}, {"pending_read","\"misc_offset\""},
             {"third","{\"vddio_cd\":[1,2,3]}"}, {"prior_display","{\"label_9\":1}"}, {"edits","{}"},
             {"clock_readbacks","[100]"}, {"probe_d2","0"}, {"unknown","[]"}}) {
        auto in = capture();
        in.members[entry.first] = parse(entry.second);
        reject([&] { decode(in); });
        ++cases;
    }
    const auto in = capture();
    reject([&] { decode(in, false, nullptr, "Pro WS TRX50-SAGE WIFI"); });
    reject([&] { decode(in, false, nullptr, "fallback", 0x8086); });
    reject([&] { decode(capture(false), true); });
    for (const std::string value : {"799", "1501", "-1", "unknown", "1.25", "4294967296"}) {
        auto edit = capture();
        edit.members["edits"] = parse("{}");
        const Edits overrides{{"lineEdit_7", value}};
        reject([&] { decode(edit, true, &overrides); });
        ++cases;
    }
    return cases + 3;
}
}

int main() {
    const auto routeCases = routes(), numericCases = conversions(), editCases = editsAndWaits(), invalidCases = rejects();
    std::cout << "TR5 rail captures: " << routeCases << " routes, " << numericCases << " conversions, "
              << editCases << " Apply/pending, " << invalidCases << " expected rejections\n";
    return 0;
}
