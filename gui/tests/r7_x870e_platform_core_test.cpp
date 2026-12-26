// SPDX-License-Identifier: GPL-2.0-only
#include "amd_pm.h"
#include "binary_fixture.h"
#include "board_panel.h"
#include "bounded_json.h"
#include "r4_x870e_a.h"
#include "r7_x870e_d.h"
#include <algorithm>
#include <cerrno>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
using Bytes = std::vector<std::uint8_t>;
unsigned checks = 0;

void expect(bool ok, const std::string &message) {
    if (!ok) throw std::runtime_error(message);
    ++checks;
}

std::string fixture(const std::string &name) {
    const std::string source = __FILE__;
    std::ifstream f(source.substr(0, source.find_last_of("/\\") + 1) + "../../analysis/fixtures/" + name,
                    std::ios::binary);
    if (!f) throw std::runtime_error("Missing fixture " + name);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

Bytes binary(const std::string &name) {
    return binary_fixture::bytes(fixture(name));
}

Json parse(const std::string &s) { return capture_json::Parser(s, amdPmCaptureMaximumBytes, 65536).parse(); }

void falseFlags(const Json &record, std::initializer_list<const char *> keys) {
    for (const auto *key : keys)
        expect(capture_json::equals(record.at(key), Json::Boolean, "false"), key);
}

std::string replaced(std::string s, const std::string &from, const std::string &to) {
    const auto pos = s.find(from);
    if (pos == std::string::npos || s.find(from, pos + from.size()) != std::string::npos)
        throw std::runtime_error("Expected one fixture token " + from);
    return s.replace(pos, from.size(), to);
}

const BoardPanelField &control(const BoardPanelResult &board, const std::string &name) {
    const auto it = std::find_if(board.fields.begin(), board.fields.end(),
        [&](const BoardPanelField &field) { return field.control == name; });
    if (it == board.fields.end()) throw std::runtime_error("Missing board field " + name);
    return *it;
}

void boardCaptures() {
    const auto ready = fixture("r7-x870e-a-pm-ready.json");
    const auto reply = decodeBoardPanelCapture(ready);
    const auto cold = decodeBoardPanelCapture(fixture("r7-x870e-a-cold.json"));
    for (const auto *r : {&reply, &cold}) {
        expect(!r->error && r->board == "x870e" && r->pciVendor == 0x1022 &&
               r->dmiProduct == "ProArt X870E-CREATOR WIFI" && r->panelTextEdits.empty(), "Board route and DMI");
        expect(control(*r, "same_boot_verified").raw == "false" &&
               control(*r, "mp5_commit_verified").raw == "false", "Board evidence flags");
    }
    expect(reply.action == "smu-pm-reply" && control(reply, "outgoing_word").raw == "0x100c1432" &&
           control(reply, "reply_codes").raw == "3,1", "Ordered PM reply");
    expect(control(reply, "pm_294_bits").raw == "0x00000000" && control(reply, "pm_294_bits").display == "0" &&
           control(reply, "mirror_bits").raw == "0x40000000" && control(reply, "mirror_bits").display == "2" &&
           control(reply, "external_reply_producer").raw == "unresolved", "Independent public and local words");
    expect(cold.action == "mp5-cold-calibration" && control(cold, "record_word_count").raw == "167" &&
           control(cold, "record_word").raw == "0x007fff7e" &&
           control(cold, "image_parameter_bits").raw == "0x4e39e83a" &&
           control(cold, "unpacker_wrote_parameter").raw == "false" &&
           control(cold, "runtime_calibration_source").raw == "unresolved", "Cold record and parameter");
    for (const auto &bad : {replaced(ready, "4130", "32902"), replaced(ready, "4130", "4098"),
                            replaced(ready, "\"ProArt X870E-CREATOR WIFI\"", "\"ProArt X670E-CREATOR WIFI\""),
                            replaced(ready, "smu-pm-reply", "board-ocp-refresh")}) {
        const auto rejected = decodeBoardPanelCapture(bad);
        expect(rejected.error != 0 && rejected.fields.empty() && rejected.panelTextEdits.empty(), "Board gate");
    }
    const auto edit = simulateBoardPanelEdit(ready, {{"pm_294_bits", "1"}});
    expect(edit.error != 0 && edit.fields.empty(), "Read-only board route");
}

AmdPmSnapshot policyAndCounterCapture() {
    const auto input = fixture("r7-x870e-platform-policy-counter.json");
    const auto pm = parseAmdPmCapture(input);
    expect(!pm.error && pm.graniteRidge && pm.version == 0x620105 && pm.capturedBytes == 1828 &&
           pm.fields.size() == 56 && pm.firmwareCores.size() == 144 && pm.firmwareCcds.size() == 12,
           "One-slot PM import");
    const auto policy = binary("r7-x870e-b-policy-late-rise.bin");
    const auto counters = parseAmdPmCapture(fixture("r7-x870e-c-counter-rates-gated.json"));
    expect(!counters.error && policy.size() == pm.raw.size() && counters.raw.size() == pm.raw.size() &&
           std::equal(policy.begin(), policy.begin() + 1204, pm.raw.begin()) &&
           std::equal(counters.raw.begin() + 1204, counters.raw.end(), pm.raw.begin() + 1204),
           "Exact, disjoint common prefix and MP5 tail");
    // Public order exported by the ef08469 native PM entry, including its final request mirror.
    const unsigned prior[] = {71,75,79,83,259,261,269,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,
                              67,68,69,70,72,76,80,84,73,77,81,85,74,78,82,86,260,262,19};
    for (std::size_t i = 0; i < sizeof(prior) / sizeof(prior[0]); ++i)
        expect(pm.fields.at(i).offset == 4 * prior[i], "Prior PM field order");
    expect(pm.fields.at(9).value == 34 && pm.fields.at(9).unit == "A" &&
           pm.fields.at(40).value == 1.125 && pm.fields.at(40).unit == "V", "Existing averaged fields");
    // Original SMU 98.84.0 public buffer, mask 2, capped_half / late_rise.
    struct Policy { unsigned index, bits; const char *unit; };
    const Policy expected[] = {
        {2,0x41a00000,"unverified"}, {3,0x41800000,"unverified"}, {4,0x41c00000,"unverified"},
        {5,0x41920000,"unverified"}, {6,0x41e00000,"unverified"}, {7,0x41c00001,"unverified"},
        {8,0x42a20000,"unverified"}, {9,0x42380001,"unverified"}, {10,0x42b40000,"unverified"},
        {11,0x42860000,"unverified"}, {63,0x42c60000,"unverified"}, {64,0x42080000,"A"},
        {270,0x41100000,"unverified"}, {271,0x3f900000,"V"}, {272,0x41880000,"unverified"}
    };
    const auto exported = amdPmJson(pm);
    const auto report = parse(exported);
    expect(report.at("platform").text == "granite-ridge" && !report.has("dmi_product") &&
           !report.has("pci_vendor"), "PM file family identity");
    falseFlags(report, {"firmware_arrays_targets_verified", "firmware_arrays_labels_verified"});
    for (std::size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        const auto &wanted = expected[i];
        const auto &field = pm.fields.at(41 + i);
        const auto &json = report.at("fields").items.at(41 + i);
        expect(field.offset == 4 * wanted.index && field.raw == wanted.bits && field.unit == wanted.unit &&
               field.raw == pm.graniteRaw.at(wanted.index).raw && json.at("reference_address_space").text == "smu_local",
               "Policy word " + std::to_string(wanted.index));
        falseFlags(json, {"same_boot_verified", "mp5_commit_verified", "physical_rail_verified",
                          "acquisition_status_verified", "runtime_write_enabled"});
    }
    const auto &rate = pm.counterRatesComparison;
    expect(rate.target == 1 && rate.width == 1 && rate.compactOrdinal == 0 && rate.samples.size() == 2,
           "Firmware target 1 uses storage ordinal 0");
    expect(rate.samples[0].cores[0].action == GranitePmCoreRateAction::GatedZero &&
           rate.samples[1].cores[0].rateTicks == 32, "Gated core and recovery interval");
    expect(rate.coreRow4[0].simulated == 0x3d133334 && rate.coreRow12[0].simulated == 0x42898000 &&
           rate.targetRow6.simulated == 0x3e000000, "Independent original MP5 collector");
    const auto &published = report.at("granite_counter_rates_comparison");
    falseFlags(published, {"same_boot_verified", "mp5_commit_verified", "physical_unit_verified",
                           "physical_core_binding_verified", "counter_event_verified", "timer_hz_verified"});
    for (const auto *row : {"core_row4", "core_row12"}) {
        const auto &values = published.at(row).items;
        expect(values.size() == 8, "Captured local core count");
        for (const auto &word : values)
            expect(capture_json::equals(word.at("matches_table"), Json::Boolean, "true"), "Captured core word");
    }
    expect(capture_json::equals(published.at("target_row6").at("matches_table"), Json::Boolean, "true") &&
           pm.firmwareCores.at(32).unit == "unverified" && pm.firmwareCores.at(96).unit == "unverified" &&
           pm.firmwareCcds.at(6).unit == "unverified", "Target word and counter units");
    const auto raw = decodeAmdPm(pm.raw, pm.version);
    expect(!raw.error && raw.counterRatesComparison.inputJson.empty() && raw.fields.at(41).raw == expected[0].bits &&
           raw.firmwareCores.at(32).raw == rate.coreRow4[0].captured, "Raw file preserves readings without history");
    const auto wrapped = parseAmdPmCapture("{\"schema_version\":1,\"command\":\"amd-pm-decode\",\"data\":{\"pm\":" +
                                          exported + "}}");
    expect(!wrapped.error && amdPmJson(wrapped) == exported, "Native CLI JSON round trip");
    auto claims = input;
    claims.insert(claims.find('{') + 1, "\"dmi_product\":\"Other board\",\"fields\":[],"
                  "\"granite_counter_rates_comparison\":{\"same_boot_verified\":true,\"mp5_commit_verified\":true},");
    expect(amdPmJson(parseAmdPmCapture(claims)) == exported, "Derived data regenerated from file inputs");
    return pm;
}

void hobOrder(bool dual, const AmdPmSnapshot &single) {
    const auto list = binary(dual ? "r7-x870e-d-mixed-dual-first.hoblist" : "r7-x870e-d-mixed-target1-first.hoblist");
    const auto lookup = inspectGraniteHobLookups(list);
    const auto status = locateAmdGraniteCoreStatus(list);
    const std::uint32_t instance = 0x102;
    const auto topology = compareAmdGraniteApobDescriptor(list, binary("granite-apob-pair-r4.apob"), &instance);
    expect(!lookup.error && !status.error && !topology.error && !topology.sameBootVerified &&
           status.recordOffset == lookup.coreOffset && topology.descriptorOffset == lookup.descriptor.offset,
           "Independent public HOB consumers");
    const std::vector<std::size_t> first{56,104,136}, second{56,104,136,dual ? 4256u : 664u};
    expect(lookup.coreGuidOffsets == (dual ? second : first) &&
           lookup.descriptorGuidOffsets == (dual ? first : second), "Ordered GUID comparisons");
    expect(status.recordOffset == (dual ? 4256u : 136u) && status.status.presenceMask == (dual ? 3u : 2u) &&
           status.status.targets[0].present == dual && status.status.targets[1].present, "First core status");
    expect(topology.descriptorOffset == (dual ? 136u : 664u) && topology.declaredBytes == (dual ? 536u : 488u) &&
           topology.pointer == (dual ? 0x123400000ULL : 0x23400000ULL) && topology.capturedBytes == 488,
           "First descriptor with independently supplied APOB file");
    const auto pair = parse(graniteHobLookupsJson(lookup));
    falseFlags(pair, {"same_boot_verified", "mp5_commit_verified", "physical_core_binding_verified",
                      "installed_dxe_provider_verified", "pointer_dereferenced", "hardware_accessed"});
    if (!dual) {
        const auto row4 = compareAmdGraniteHobPmRow(status.status, single.raw, single.version, 4);
        const auto row6 = compareAmdGraniteHobPmTargetRow(status.status, single.raw, single.version, 6);
        expect(!row4.error && row4.targets[0][0].pmSlot < 0 && row4.targets[1][0].pmSlot == 0 &&
               row4.targets[1][0].raw == 0x3d133334 && row4.targets[1][0].byteOffset == 0x534, "HOB / PM core row");
        expect(!row6.error && row6.targets[0].pmSlot < 0 && row6.targets[1].raw == 0x3e000000 &&
               row6.targets[1].byteOffset == 0x70c, "HOB / PM target row");
    } else {
        expect(compareAmdGraniteHobPmRow(status.status, single.raw, single.version, 4).error != 0,
               "Two-target list with one-slot PM");
    }
}

void priorCaptures() {
    const auto services = parseAmdPmCapture(fixture("r6-x870e-common-services.json"));
    expect(!services.error && services.commonServiceWords.word289.rawWord == 0x01000001 &&
           services.counterRatesComparison.samples.empty(), "R6 common services");
    const auto published = parse(services.commonServiceComparison.resultJson);
    falseFlags(published, {"same_boot_verified", "mp5_commit_verified"});
    expect(published.at("word_294").at("mirror_bits").items.at(0).text == "1109917696" &&
           published.at("word_294").at("pm_bits").text == "0", "R6 local fallback");
    const auto prefix = parseAmdPmCapture(fixture("r6-x870e-common-prefix.json"));
    expect(prefix.error == -EMSGSIZE && prefix.fields.empty() && prefix.commonServiceWords.word294.byteCount == 2 &&
           prefix.commonServiceWords.word294.bytesHex == "cdab", "R6 short common prefix");
    const auto model = parseAmdPmCapture(fixture("r6-x870e-context-model.json"));
    const auto wait = parseAmdPmCapture(fixture("r6-x870e-context-wait.json"));
    expect(!model.error && !wait.error && parse(model.contextModelComparison.resultJson).at("model").at("point_count").text == "9" &&
           parse(wait.contextModelComparison.resultJson).at("context").at("stopped_slot").text == "38", "R6 context cases");
}
}

int main() {
    boardCaptures();
    const auto pm = policyAndCounterCapture();
    hobOrder(false, pm);
    hobOrder(true, pm);
    priorCaptures();
    std::cout << checks << " X870E public entry checks passed\n";
}
