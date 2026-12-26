// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "intel_memory.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>

using namespace octool::core;
using capture_json::Json;

namespace {
unsigned boardLoads = 0, readOnlyRejections = 0, simulatedEdits = 0, memoryLoads = 0, vfRows = 0, channelRows = 0;

void require(bool condition, const std::string &message) {
    if (!condition) throw std::runtime_error(message);
}

std::string readFile(const std::string &relative) {
    const std::string source = __FILE__;
    const std::string base = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream in(base + "../../" + relative, std::ios::binary);
    require(in.good(), "Cannot open " + relative);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string fixture(const std::string &name) {
    return readFile("analysis/fixtures/" + name + ".json");
}

Json evidence(const std::string &track) {
    const auto text = readFile("docs/validation/r7-z790-" + track + "-rea.json");
    return capture_json::Parser(text, 256 * 1024, 32768).parse();
}

BoardPanelResult board(const std::string &name, const std::string &action, bool editable = false) {
    const auto input = fixture(name);
    const auto r = decodeBoardPanelCapture(input);
    const bool global = name.compare(0, 10, "r7-global-") == 0;
    require(!r.error && r.action == action && r.board == (global ? "global" : "z790") &&
            r.pciVendor == 0x8086 && !r.fields.empty(), name + ": " + r.detail);
    ++boardLoads;
    require(editable == !r.panelTextEdits.empty(), name + " editor state");
    if (!editable) {
        const auto edit = simulateBoardPanelEdit(input, {});
        require(edit.error && edit.fields.empty() && edit.panelTextEdits.empty(), name + " accepted generic Apply");
        ++readOnlyRejections;
    }
    return r;
}

const BoardPanelField &field(const BoardPanelResult &r, const std::string &name) {
    for (const auto &f : r.fields) if (f.control == name) return f;
    throw std::runtime_error(r.action + " missing " + name);
}

void display(const BoardPanelResult &r, const std::string &name, const std::string &expected) {
    const auto &f = field(r, name);
    require(f.visible && f.display == expected, r.action + " " + name + ": " + f.display);
}

Json memory(const std::string &name, unsigned version) {
    const auto snapshot = parseIntelMemoryCapture(fixture(name));
    require(snapshot.valid && !snapshot.error && snapshot.offline && snapshot.version == version, name + ": " + snapshot.detail);
    const auto text = intelMemoryJson(snapshot);
    const auto imported = parseIntelMemoryCapture(text);
    require(imported.valid && intelMemoryJson(imported) == text, name + " exported capture reimport");
    ++memoryLoads;
    return capture_json::Parser(text).parse();
}

void timingPages() {
    // One complete mapped ELF page, including repeated offsets with independent returns.
    const std::pair<const char *, unsigned> published[] = {
        {"reset_on_command",5}, {"reset_delay",2}, {"tCAL",2}, {"tXPDLL",98}, {"tXP",31},
        {"tAONPD",11}, {"tZQCS",1365}, {"oref_ri",130}, {"refresh_hp_wm",6}, {"refresh_panic_wm",11},
        {"tREFIx9",57}, {"tXSDLL",6808}, {"tZQOPER",418}, {"tMOD",109}, {"Ref_interval",7201},
        {"Ref_stagger_en",1}, {"ref_stagger_mode",0}, {"Disable_stolen_refresh",1}, {"en_ref_type_display",0},
        {"ODT_Read_Duration",4}, {"ODT_Read_Delay",9}, {"ODT_Write_Duration",12}, {"ODT_Write_Delay",7},
        {"dis_odt",0}, {"dis_async_odt",1}, {"Write_Early_ODT",0}
    };
    const auto page = memory("r7-z790-a-self-refresh", 7);
    const auto &rows = page.at("fields").items;
    require(rows.size() == sizeof(published) / sizeof(published[0]), "26-row timing group");
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const std::string name = published[i].first, value = std::to_string(published[i].second);
        std::string line = name;
        line.resize(50, ' ');
        require(rows[i].at("name").text == name && rows[i].at("display").text == value &&
                rows[i].at("original_line").text == line + value + '\n', "Timing text at " + name);
    }
    const auto old = memory("r6-z790-refresh-rows", 6);
    require(old.at("fields").items.size() == 13 && old.at("trefi_comparison").text == "different" &&
            !old.at("fields").items[0].has("original_line"), "R6 MMIO and mailbox tREFi views");
    const auto waiting = memory("r6-z790-refresh-wait", 6);
    require(waiting.at("controller").text == "1" && waiting.at("fields").items.size() == 11 &&
            waiting.at("capture_timeout").text == "true", "R6 retained timing capture");
    for (const auto &row : waiting.at("fields").items)
        require(row.at("display").kind == Json::Null && row.at("buffered").kind == Json::Number, "R6 buffered row");
}

void processorReports() {
    const auto ratio = board("r7-z790-a-core-ratio", "core-ratio-report");
    const auto frequency = board("r7-z790-a-core-frequency", "core-frequency-report");
    const char *ratios[] = {"60.5", "59.5", "48.8334", "56.3333"};
    const char *granular[] = {"-75", "50", "33.33", "-50"};
    const char *mhz[] = {"P 4089", "E 4189", "E 4289", "P 4389"};
    const char *topology[] = {"P / group 0 / target 7", "E / group 1 / target 2",
                              "E / group 0 / target 9", "P / group 1 / target 4"};
    for (unsigned i = 0; i < 4; ++i) {
        const auto n = std::to_string(i);
        display(ratio, "ratio_" + n, ratios[i]);
        display(ratio, "granular_" + n, granular[i]);
        display(frequency, "frequency_" + n, mhz[i]);
        display(ratio, "topology_" + n, topology[i]);
        display(frequency, "topology_" + n, topology[i]);
    }
}

void ocmb() {
    const std::string read = "ocmb-ring-atom-read";
    const auto elf = board("r7-z790-b-ring-atom-linux", read);
    const auto pe = board("r7-z790-b-ring-atom-windows", read);
    display(elf, "Rd_150max_ring_ratio", "38");
    display(elf, "Rd_150max_atom_ratio", "31");
    display(pe, "Rd_150max_ring_ratio", "46");
    display(pe, "Rd_150max_atom_ratio", "36");
    display(board("r7-z790-b-atom-panel", read), "atom_panel_ratio", "34");
    const auto limits = board("r7-z790-b-ring-vector", read);
    display(limits, "ring_limit_max", "40");
    display(limits, "ring_limit_min", "192");
    const auto reported = board("r7-z790-b-ring-report", read);
    display(reported, "ring_limit_max", "48");
    display(reported, "ring_limit_min", "22");
    display(reported, "reported_ring_ratio", "46");

    const std::string sample = "r7-z790-b-ring-apply";
    const auto apply = board(sample, "ocmb-ring-atom-apply", true);
    display(apply, "domain_2", "Min Ring Ratio");
    display(apply, "ring_limit_max", "48");
    display(apply, "ring_limit_min", "26");
    const char *labels[] = {"OCMB Max Ring Ratio", "OCMB Max Atom Ratio"};
    for (unsigned row = 7; row <= 8; ++row) {
        const auto selected = simulateBoardPanelEdit(fixture(sample), {{"domain_2", std::to_string(row)}, {"lineEdit_2", "36"}});
        require(!selected.error, selected.detail);
        display(selected, "domain_2", labels[row - 7]);
        display(selected, "setter_argument", "36");
        display(selected, "notice", "Applied!");
        ++simulatedEdits;
    }
    const auto edit = simulateBoardPanelEdit(fixture(sample), {{"domain_2", "10"}, {"lineEdit_2", "44"}});
    require(!edit.error, edit.detail);
    display(edit, "domain_2", "Max Ring Ratio");
    display(edit, "ring_limit_max", "44");
    display(edit, "ring_limit_min", "28");
    display(edit, "notice", "Applied!");
    ++simulatedEdits;
    // The read view has independent operands. Opening it after an edit keeps its captured limits.
    const auto reopened = board("r7-z790-b-ring-report", read);
    display(reopened, "ring_limit_min", "22");
    display(reopened, "reported_ring_ratio", "46");

    const auto selected = board("r6-z790-ocmb-selected", "ocmb-ratio-write", true);
    const auto bulk = board("r6-z790-ocmb-bulk", "ocmb-ratio-write", true);
    require(field(selected, "domain_2").raw == "5" && field(selected, "lineEdit_75").visible &&
            field(bulk, "domain_2").raw == "6" && !field(bulk, "lineEdit_75").visible, "R6 OCMB row selection");
    display(bulk, "notice", "Applied!");
    display(board("r6-z790-ocmb-report", "ocmb-ratio-read"), "ratio", "41.75");
    const auto partial = board("r6-z790-ocmb-short", "ocmb-ratio-read");
    require(field(partial, "boundary").raw == "unconfirmed_busy", "R6 independent incomplete observation");
}

void channelPages() {
    const auto reference = evidence("c");
    const char *samples[] = {"mc0-ch0", "mc1-ch0", "mc0-ch1", "mc1-ch1", "retained"};
    const unsigned displayed[] = {1, 2, 3, 4, 2};
    const auto &pages = reference.at("pages").items;
    require(pages.size() == 4, "Four archived Linux ADL pages");
    for (unsigned i = 0; i < 5; ++i) {
        const auto r = board(std::string("r7-z790-c-adl-times-") + samples[i], "adl-times-channel-report");
        const auto &expected = pages.at(displayed[i] - 1);
        const auto &rows = expected.at("rows").items;
        require(rows.size() == 44 && r.fields.size() == 47, "44 ADL rows plus publication and targets");
        require(field(r, "requested_target").raw == std::to_string(i == 4 ? 3 : displayed[i]) &&
                field(r, "displayed_target").raw == expected.at("target").text, "ADL published target");
        display(r, "capture_state", i == 4 ? "retained" : "published");
        for (std::size_t j = 0; j < rows.size(); ++j) {
            const auto &row = r.fields.at(3 + j);
            require(row.visible && row.control == "report_row_" + std::to_string(j) &&
                    row.label == rows[j].at("label").text && row.display == rows[j].at("value").text,
                    std::string(samples[i]) + " " + row.control);
            ++channelRows;
        }
    }
}

void vfPoints() {
    const auto reference = evidence("d");
    for (const bool windows : {false, true}) {
        const std::string edition = windows ? "windows" : "linux";
        const auto menu = board("r7-z790-d-vf-points-" + edition, "vf-points-list");
        const std::string refreshedDomain = windows ? "ring" : "core";
        const auto refresh = board("r7-z790-d-vf-refresh-" + refreshedDomain, "vf-points-refresh");
        display(menu, "capture_state", "complete");
        display(refresh, "capture_state", "complete");
        require(field(refresh, refreshedDomain + ".cleared_rows").raw == "15", "VF prior list clearance");
        const auto &publications = reference.at("editions").at(windows ? "pe" : "elf").at("publications").items;
        for (const auto &published : publications) {
            const auto &domain = published.at("domain").text;
            const bool fromMenu = published.at("stage").text == "menu";
            if (!fromMenu && domain != refreshedDomain) continue;
            const auto &result = fromMenu ? menu : refresh;
            const auto &rows = published.at("rows").items;
            require(rows.size() == 15, "Original VF list size");
            for (std::size_t i = 0; i < rows.size(); ++i) {
                display(result, domain + ".listWidget." + std::to_string(i + 1), rows[i].text);
                ++vfRows;
            }
            display(result, domain + ".selected_row", published.at("selected_row").text);
        }
    }
    require(vfRows == 90, "Four menu lists and two refresh lists");
}

void globalAndInputRouting() {
    const auto identity = board("r7-global-host-identity", "host-bridge-identity");
    require(field(identity, "host_bridge_vendor").raw == "32902" && field(identity, "host_bridge_device").raw == "42752" &&
            field(identity, "adl_selected").raw == "true", "Global host bridge identity");
    const auto timings = board("r7-global-host-timings", "adl-timing-reads");
    require(field(timings, "adl_trfc").raw == "512" && field(timings, "adl_trefi").raw == "31200", "Global timing reads");
    for (const bool windows : {false, true}) {
        const auto r = board(std::string("r7-global-route-startup-") + (windows ? "windows" : "linux"), "startup-menu");
        display(r, "dmi_product", "ROG MAXIMUS Z790 HERO");
        display(r, "action_count", windows ? "91" : "87");
    }
    const auto route = board("r7-global-route-z790-workstation", "menu-route");
    display(route, "menu_caption", "Intel W MB");
    display(route, "window_1", "w790_mb");
    display(route, "window_2", "w790_vrm_module");
    require(!parseIntelMemoryCapture(fixture("r7-z790-c-adl-times-mc0-ch0")).valid, "Board page parsed as MMIO");
    const auto wrongPanel = decodeBoardPanelCapture(fixture("r7-z790-a-self-refresh"));
    require(wrongPanel.error && wrongPanel.fields.empty(), "Timing snapshot parsed as a board");
    for (const bool fromGlobal : {false, true}) {
        auto input = fixture(fromGlobal ? "r7-global-host-identity" : "r7-z790-a-core-ratio");
        const std::string before = fromGlobal ? "\"global\"" : "\"z790\"";
        const auto pos = input.find(before, input.find("\"board\""));
        require(pos != std::string::npos && input.find(before, pos + before.size()) == std::string::npos, "Fixture board identity");
        input.replace(pos, before.size(), fromGlobal ? "\"z790\"" : "\"global\"");
        const auto result = decodeBoardPanelCapture(input);
        require(result.error && result.fields.empty() && result.panelTextEdits.empty(), "Cross-board dispatch");
    }
}
}

int main() {
    try {
        timingPages();
        processorReports();
        ocmb();
        channelPages();
        vfPoints();
        globalAndInputRouting();
        std::cout << "Z790 public platform: " << boardLoads << " board imports, " << readOnlyRejections
                  << " rejected read-only Applies, " << simulatedEdits << " simulated edits, " << memoryLoads
                  << " timing imports and reimports, 2 cross-format and 2 cross-board rejections, " << channelRows
                  << " ADL rows including 44 retained, " << vfRows << " VF rows.\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
