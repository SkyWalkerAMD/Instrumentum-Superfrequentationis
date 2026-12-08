// SPDX-License-Identifier: GPL-2.0-only
#include "r7_global_bus.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
unsigned cases = 0, rejected = 0, assertions = 0;

void expect(bool valid, const std::string &message) {
    if (!valid) throw std::runtime_error(message);
    ++assertions;
}

Json document(const std::string &name) {
    const std::string source = __FILE__;
    std::ifstream in(source.substr(0, source.find_last_of("/\\") + 1) + "../../" + name, std::ios::binary);
    expect(in.is_open(), "Missing file " + name);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    return capture_json::Parser(text, 262144, 32768).parse();
}
Json fixture(const std::string &name) { return document("analysis/fixtures/r7-global-bus-" + name + ".json"); }
Json &inputs(Json &doc) { return doc.members.at("inputs"); }
std::vector<Json> &reads(Json &doc) { return inputs(doc).members.at("reads").items; }
Json parse(const std::string &text) { return capture_json::Parser(text).parse(); }
Json number(unsigned n) { return parse(std::to_string(n)); }
Json byteArray(const std::string &hex) {
    Json value = parse("[]");
    for (std::size_t i = 0; i < hex.size(); i += 2)
        value.items.push_back(number(16 * capture_json::hexDigit(hex[i]) + capture_json::hexDigit(hex.at(i + 1))));
    return value;
}

BoardPanelResult run(const Json &doc, const std::map<std::string, std::string> *edits = nullptr) {
    ++cases;
    BoardPanelResult r;
    r.board = doc.at("board").text;
    r.action = doc.at("action").text;
    r.pciVendor = static_cast<std::uint16_t>(capture_json::uint(doc.at("pci_vendor"), 65535));
    decodeR7GlobalBus(doc.at("inputs"), r, edits);
    expect(!r.error && r.panelTextEdits.empty(), "Unexpected error or editable control");
    return r;
}
const BoardPanelField &field(const BoardPanelResult &r, const std::string &id) {
    for (const auto &f : r.fields) if (f.control == id) return f;
    throw std::runtime_error("Missing field " + id);
}
void pair(const BoardPanelResult &r, const std::string &id, const std::string &raw, const std::string &display) {
    const auto &f = field(r, id);
    expect(f.raw == raw && f.display == display && f.visible, id + " [" + f.raw + "][" + f.display + "]");
}
void reject(const Json &doc, const std::map<std::string, std::string> *edits = nullptr) {
    try { run(doc, edits); }
    catch (const std::invalid_argument &) { ++rejected; return; }
    throw std::runtime_error("Invalid telemetry capture accepted");
}

void fixtureCases() {
    const auto byte = run(fixture("smbus-byte"));
    pair(byte, "payload_provenance", "finite mock data registers", "unverified");
    pair(byte, "label_14", "130", "1030");
    pair(byte, "label_14_status", "bf", "ready");
    pair(byte, "label_14_source", "22/01", "Rd_ECSMB_Byte");
    const auto word = run(fixture("smbus-word"));
    pair(word, "label_26", "41251", "291");
    pair(word, "label_26_payload", "23a1", "2/2");
    expect(field(word, "label_26_status").display == "poll-limit" &&
           field(word, "label_26_counts").raw == "1/52/51", "Word deadline");
    const auto block = run(fixture("smbus-block"));
    pair(block, "label_9", "91f15584", "11580");
    expect(field(block, "label_9_return").label == "FIVRA_1.8V_In reader return / staged mV", "Block voltage unit");
    pair(block, "label_9_length_setups", "2", "2");
    const auto late = run(fixture("smbus-block-late"));
    pair(late, "label_9_return", "91f15584", "11580");
    pair(late, "label_9", "", "prior");
    expect(field(late, "outcome").raw == "before-final-ocp" && field(late, "qt_setters").raw == "0",
           "Completed block before publication");
    auto w790 = fixture("ec-w790-short-word");
    const auto shortWord = run(w790);
    pair(shortWord, "label_12_payload", "7f", "1/2");
    pair(shortWord, "label_12_return", "", "");
    pair(shortWord, "label_12", "", "1180");
    pair(shortWord, "label_13_return", "131", "790");
    pair(shortWord, "label_13", "", "830");
    expect(field(shortWord, "mc_read_envelope").raw == "hold select-read-page" &&
           field(shortWord, "published_controls").raw.empty(), "Stopped W790 word");
    reads(w790).back().members.at("available_data").items.push_back(number(20));
    const auto full = run(w790);
    pair(full, "label_12", "5247", "1201");
    pair(full, "label_13", "131", "790");
    pair(full, "label_14", "4", "1090");
    pair(full, "label_16", "130", "1000");
    expect(field(full, "mc_read_envelope").raw == "hold select-read-page restore" &&
           field(full, "published_controls").raw == "label_12 label_13 label_14 label_16", "W790 publication order");
    const auto partial = run(fixture("ec-w890-publication"));
    pair(partial, "label_13", "4", "860");
    pair(partial, "label_14", "", "1060");
    pair(partial, "label_14_return", "131", "1020");
    expect(field(partial, "published_controls").raw == "label_13" && field(partial, "qt_setters").raw == "15",
           "Interrupted W890 publication");
}

void nativeExamples(Json doc, const Json &examples, unsigned width, bool windows) {
    const std::string id = reads(doc)[0].at("control").text;
    for (const auto &example : examples.items) {
        auto &row = reads(doc)[0];
        auto &status = row.members.at("status").items;
        status.clear();
        for (const auto &run : example.at("capture_status_runs_value_count").items)
            status.insert(status.end(), capture_json::uint(run.items.at(1), 103), run.items.at(0));
        const auto &hex = example.at("capture_data_hex").text;
        row.members.at("available_data") = byteArray(hex);
        const auto r = run(doc);
        const auto boundary = example.at("boundary").text;
        const std::string outcome = boundary == "returned" ? boundary :
                                    (boundary == "capture-ended-at-data" ? "data/" : "status/") + id;
        expect(field(r, "outcome").raw == outcome, "Original helper boundary");
        expect(field(r, id + "_status").display == example.at("observed_poll_exit").text, "Original poll exit");
        expect(field(r, id + "_counts").raw == example.at("launches").text + "/" +
               example.at("status_samples").text + "/" + example.at("delays").text, "Original poll counters");
        const unsigned n = capture_json::uint(example.at("data_bytes"), width);
        pair(r, id + "_payload", hex.substr(0, n * 2u), std::to_string(n) + "/" + std::to_string(width));
        const auto &value = example.at("result");
        expect(field(r, id + "_return").raw == (value.kind == Json::Null ? "" : value.text), "Original raw return");
        expect(field(r, "bank_selects").raw == (windows ? "1" : "0"), "Bank select after retries");
        if (width == 4) expect(field(r, id + "_length_setups").raw == example.at("length_setups").text,
                               "Original block length setup count");
        if (boundary != "returned") pair(r, id, "", "prior");
    }
}

void statusDomain(Json doc, unsigned width) {
    const auto id = reads(doc)[0].at("control").text;
    for (unsigned n = 0; n < 256; ++n) {
        auto &row = reads(doc)[0];
        row.members.at("status").items = {number(n)};
        if (n < 128) row.members.at("status").items.push_back(number(128u | (n ^ 33u)));
        auto &data = row.members.at("available_data").items;
        data.clear();
        for (unsigned i = 0; i < width; ++i) data.push_back(number((n + 71u * i) & 255u));
        const auto r = run(doc);
        const unsigned word = n | (((n + 71u) & 255u) << 8);
        const unsigned code = ((n + 142u) & 255u) | (((n + 213u) & 15u) << 8);
        const int byteMv = 1050 + 10 * (n < 128 ? static_cast<int>(n) : 128 - static_cast<int>(n));
        const std::string displayed = width == 1 ? std::to_string(byteMv) : width == 2 ? std::to_string(word & 4095u) :
                                      std::to_string(code == 0 ? 0u : (code + 49u) * 10u);
        expect(field(r, id).display == displayed && field(r, id + "_return").display == displayed,
               "Status and data interpretation");
        expect(field(r, id + "_counts").raw == (n < 128 ? "1/2/1" : "1/1/0") &&
               field(r, id + "_status").display == "ready", "Status bit seven and delayed ready");
    }
}

void denialsAndPrefixes(Json doc) {
    inputs(doc).members.erase("cut");
    const auto original = reads(doc);
    for (std::size_t i = 0; i < original.size(); ++i) {
        const auto id = original[i].at("control").text;
        auto &rows = reads(doc);
        rows.assign(original.begin(), original.begin() + static_cast<std::ptrdiff_t>(i));
        const auto prefix = run(doc);
        expect(field(prefix, "outcome").raw == "before-read/" + id, "Missing next named read");
        Json denial = parse("{\"denied\":true}");
        denial.members["control"] = original[i].at("control");
        rows.push_back(denial);
        const auto r = run(doc);
        pair(r, id + "_status", "", "mock-denied");
        pair(r, id + "_counts", "0/0/0", "0/0/0");
        pair(r, id + "_return", "", "");
        expect(field(r, "outcome").raw == "mock-denied/" + id &&
               field(r, "published_controls").raw.empty(), "Denied mock stops before data or publication");
        for (const auto &label : inputs(doc).at("prior_labels").members) pair(r, label.first, "", label.second.text);
    }
}

void malformed() {
    const auto base = fixture("smbus-block");
    auto bad = base;
    for (const auto &key : {"address", "write", "command", "extra"}) {
        bad = base; reads(bad)[0].members[key] = number(0); reject(bad);
    }
    const auto changed = [&](const char *name, const char *value) {
        auto doc = base; reads(doc)[0].members[name] = parse(value); reject(doc);
    };
    changed("available_data", "[1,2,3,4,5]"); changed("available_data", "[256]");
    changed("available_data", "null"); changed("status", "[128,1]"); changed("status", "128");
    changed("status", "[128.01]"); changed("status", "[true]"); changed("status", "[-1]");
    changed("control", "\"label_14\""); changed("denied", "true");
    bad = base; reads(bad)[0].members["status"].items.assign(104, number(0)); reject(bad);
    bad = base; reads(bad).push_back(reads(bad).front()); reject(bad);
    bad = base; reads(bad)[0].members.erase("status"); reject(bad);
    bad = base; reads(bad)[0] = parse("{\"control\":\"label_9\",\"denied\":false}"); reject(bad);
    bad = base; inputs(bad).members["profile"].text = "unlisted"; reject(bad);
    bad = base; inputs(bad).members["source_build"].text = "unknown"; reject(bad);
    bad = base; inputs(bad).members["prior_labels"] = parse("{\"label_9\":0}"); reject(bad);
    bad = base; inputs(bad).members["prior_labels"].members["other"] = number(0); reject(bad);
    bad = base; inputs(bad).members["raw_access"] = number(0); reject(bad);
    bad = base; inputs(bad).members["cut"] = parse("\"before-pch-v105-setter\""); reject(bad);
    bad = fixture("smbus-block-late"); reads(bad)[0].members["status"].items.clear(); reject(bad);
    bad = fixture("ec-w890-publication"); reads(bad)[0].members["available_data"].items.clear(); reject(bad);
    bad = base; bad.members["action"].text = "ec-rail-telemetry"; reject(bad);
    bad = base; bad.members["board"].text = "w890"; reject(bad);
    bad = base; bad.members["pci_vendor"] = number(0x1022); reject(bad);
    const std::map<std::string, std::string> edits{{"label_9", "1"}};
    reject(base, &edits);
    pair(run(base), "label_9", "91f15584", "11580");
}
}

int main() {
    fixtureCases();
    const auto report = document("docs/validation/r7-global-smbus-rea.json");
    for (const auto *kind : {"byte", "word", "block"}) {
        auto doc = fixture(std::string("smbus-") + kind);
        const auto width = capture_json::uint(report.at("fixed_inputs").at(kind).at("bytes_requested"), 4);
        for (bool windows : {false, true}) {
            inputs(doc).members.at("source_build").text = windows ? "windows-1506" : "linux-1506";
            nativeExamples(doc, report.at("matched_transport_cases").at(kind).at("named_examples"), width, windows);
            statusDomain(doc, width);
        }
        denialsAndPrefixes(doc);
    }
    denialsAndPrefixes(fixture("ec-w790-short-word"));
    denialsAndPrefixes(fixture("ec-w890-publication"));
    malformed();
    std::cout << cases << " fixed telemetry captures, " << rejected << " expected rejections, "
              << assertions << " checks\n";
}
