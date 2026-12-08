// SPDX-License-Identifier: GPL-2.0-only
#include "amd_pm.h"
#include "bounded_json.h"
#include "r7_x870e_b.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>

using namespace octool::core;
namespace {
using capture_json::Json;
using Bytes = std::vector<std::uint8_t>;
const unsigned newWords[] = {2,3,4,5,6,7,8,9,10,11,63,64,270,271,272};
const std::uint32_t versions[] = {0x620105, 0x620205};

std::string file(const std::string &path) {
    const std::string source = __FILE__;
    const auto folder = source.substr(0, source.find_last_of("/\\") + 1);
    std::ifstream stream(folder + "../../" + path, std::ios::binary);
    assert(stream.good());
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}
Json parse(const std::string &s) { return capture_json::Parser(s, amdPmCaptureMaximumBytes, 65536).parse(); }
unsigned integer(const Json &value) { return capture_json::uint(value, UINT32_MAX); }

Bytes wire(const Json &payload, const Json &indices, unsigned size) {
    Bytes result(size, 0);
    const auto &hex = payload.at("wire_le_hex").text;
    assert(hex.size() == indices.items.size() * 8);
    std::size_t pos = 0;
    for (const auto &index : indices.items) {
        const auto start = integer(index) * 4;
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned hi = capture_json::hexDigit(hex.at(pos++)), lo = capture_json::hexDigit(hex.at(pos++));
            assert(hi < 16 && lo < 16);
            result.at(start + i) = static_cast<std::uint8_t>(hi * 16 + lo);
        }
    }
    return result;
}

std::map<unsigned, const AmdPmField *> named(const AmdPmSnapshot &snapshot) {
    std::map<unsigned, const AmdPmField *> byWord;
    std::vector<unsigned> published;
    for (const auto &f : snapshot.fields) {
        assert(f.offset % 4 == 0 && byWord.emplace(f.offset / 4, &f).second);
        if (f.group == GranitePmPolicyPublicationGroup) published.push_back(f.offset / 4);
    }
    assert(published == std::vector<unsigned>(std::begin(newWords), std::end(newWords)));
    return byWord;
}

double decoded(std::uint32_t bits) {
    float value;
    static_assert(sizeof(value) == sizeof(bits), "binary32 required");
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

const char *kind(const Json &reference) {
    const auto &storage = reference.at("storage").text;
    if (storage == "direct binary32") return "direct";
    if (storage == "binary32 mean") return "sample_mean";
    assert(storage == "binary32 maximum from zeroed accumulator");
    return "sample_maximum";
}

void checkMetadata(const Json &field, const Json &reference, unsigned index) {
    assert(field.at("name").text == reference.at("name").text);
    assert(field.at("unit").text == reference.at("unit").text);
    assert(field.at("group").text == GranitePmPolicyPublicationGroup);
    assert(field.at("producer_kind").text == kind(reference));
    assert(field.at("producer_evidence").text == "granite-smu-98.84.0-replay");
    assert(!field.at("producer_note").text.empty());
    assert(field.at("reference_address_space").text == "smu_local");
    assert(capture_json::word(field.at("producer_source_address")) == std::stoul(reference.at("source").text, nullptr, 16));
    assert(field.has("unit_evidence") == (index == 64 || index == 271));
    assert(field.has("legacy_quirk") == (index >= 2 && index <= 11));
    if (field.has("unit_evidence")) assert(field.at("unit_evidence").text == "granite-smu-98.84.0-static");
    if (field.has("legacy_quirk")) assert(field.at("legacy_quirk").text == "granite_pm_policy_direct_word_can_postdate_companion_samples");
    for (const char *key : {"same_boot_verified", "mp5_commit_verified", "acquisition_status_verified", "capture_firmware_verified",
         "freshness_verified", "setting_readback_verified", "physical_rail_verified", "runtime_write_enabled", "reference_addresses_are_host_addresses"})
        assert(capture_json::equals(field.at(key), Json::Boolean, "false"));
    if (index == 64) assert(integer(field.at("mean_word")) == 50 && integer(field.at("firmware_channel")) == 0);
    if (index == 271) assert(integer(field.at("mean_word")) == 19 && capture_json::equals(field.at("measurement"), Json::Boolean, "false"));
}

unsigned oracleCases() {
    const auto matrix = parse(file("analysis/fixtures/r7-x870e-b-publication-oracle.json"));
    const auto reference = parse(file("docs/validation/r7-x870e-b-rea.json"));
    assert(matrix.at("r7_case_set_sha256").text == reference.at("case_set_sha256").text);
    assert(integer(matrix.at("common_prefix_bytes")) == 1204);
    const auto &indices = matrix.at("expected_word_indices").items;
    std::set<std::string> cases;
    std::set<unsigned> payloads;
    for (const auto &layout : matrix.at("layouts").items) {
        const unsigned version = capture_json::word(layout.at("version")), size = integer(layout.at("bytes"));
        const unsigned mask = integer(layout.at("mask"));
        assert(mask >= 1 && mask <= 3 && version == versions[mask == 3 ? 1 : 0] && amdPmTableSize(version) == size);
        for (const auto &scenario : matrix.at("cases").items) {
            const auto id = integer(scenario.at("payload"));
            const auto &payload = matrix.at("payloads").items.at(id);
            const auto bytes = wire(payload, matrix.at("wire_word_indices"), size);
            const auto snapshot = decodeAmdPm(bytes, version);
            assert(!snapshot.error && snapshot.raw == bytes);
            const auto fields = named(snapshot);
            const auto json = parse(amdPmJson(snapshot));
            std::map<unsigned, const Json *> published;
            for (const auto &f : json.at("fields").items) published.emplace(capture_json::word(f.at("offset")) / 4, &f);
            const auto &expected = payload.at("expected_raw").items;
            assert(expected.size() == indices.size() && indices.size() == 17);
            for (std::size_t n = 0; n < indices.size(); ++n) {
                const auto index = integer(indices[n]), bits = capture_json::word(expected[n]);
                const auto &f = *fields.at(index);
                const auto &j = *published.at(index);
                assert(f.raw == bits && !f.error && f.value == decoded(bits) && !f.scaled && !f.clock);
                assert(capture_json::word(j.at("raw")) == bits && std::stod(j.at("stored_value").text) == f.value);
                if (index == 19 || index == 50) {
                    assert(f.name.find("averaged") != std::string::npos && f.unit == (index == 19 ? "V" : "A"));
                    assert(!*granitePmPolicyPublicationStatus(f));
                } else {
                    checkMetadata(j, reference.at("fields").at(std::to_string(index).c_str()), index);
                    const std::string status = granitePmPolicyPublicationStatus(f);
                    assert(status == (f.producerKind == "direct" ? "Direct firmware policy" :
                        f.producerKind == "sample_mean" ? "Consumer subrecord sample mean" : "Sample maximum from zero"));
                }
            }
            const auto &profile = scenario.at("profile").text, &sequence = scenario.at("sequence").text;
            assert(cases.insert(std::to_string(mask) + "/" + profile + "/" + sequence).second);
            payloads.insert(id);
            if (profile == "base" && sequence == "rise") {
                assert(fields.at(50)->value == 64 && fields.at(64)->value == 94);
                assert(fields.at(19)->value == 1.25 && fields.at(271)->value == 1.375);
            }
            if (profile == "capped_half" && sequence == "late_rise") {
                assert(fields.at(2)->value == 20 && fields.at(3)->value == 16);
                if (mask == 1) {
                    const auto binary = file("analysis/fixtures/r7-x870e-b-policy-late-rise.bin");
                    assert(bytes == Bytes(binary.begin(), binary.end()));
                }
            }
        }
    }
    assert(cases.size() == 84 && payloads.size() == 21);
    return static_cast<unsigned>(cases.size());
}

unsigned encodings() {
    unsigned count = 0;
    for (const auto version : versions) for (std::uint32_t bits : {0u, 0x80000000u, 1u, 0x80000001u,
         0xbf800000u, 0x7f7fffffu, 0xff7fffffu, 0x7f800000u, 0xff800000u, 0x7f800001u, 0xffc12345u}) {
        Bytes raw(amdPmTableSize(version), 0);
        for (unsigned index : newWords) for (unsigned i = 0; i < 4; ++i)
            raw.at(index * 4 + i) = static_cast<std::uint8_t>(bits >> (8 * i));
        const auto snapshot = decodeAmdPm(raw, version);
        const auto fields = named(snapshot);
        const bool invalid = (bits & 0x7f800000u) == 0x7f800000u;
        assert(snapshot.error == (invalid ? -EDOM : 0));
        const auto json = amdPmJson(snapshot);
        assert(amdPmJson(parseAmdPmCapture(json)) == json);
        const auto capture = parse(json);
        for (const auto &j : capture.at("fields").items) {
            if (j.at("group").text != GranitePmPolicyPublicationGroup) continue;
            const auto &f = *fields.at(capture_json::word(j.at("offset")) / 4);
            assert(f.raw == bits && f.error == (invalid ? -EDOM : 0));
            assert(j.at("stored_value").kind == (invalid ? Json::Null : Json::Number));
            if (!invalid) assert(f.value == decoded(bits) && std::signbit(f.value) == std::signbit(decoded(bits)));
            ++count;
        }
        assert(!fields.at(19)->error && !fields.at(50)->error);
    }
    assert(count == 330);
    return count;
}

unsigned captureBoundaries() {
    unsigned checked = 0;
    for (const auto version : versions) {
        const auto size = amdPmTableSize(version);
        for (std::size_t wrong : {std::size_t(0), std::size_t(1204), size - 1, size + 1, amdPmTableSize(version == versions[0] ? versions[1] : versions[0])}) {
            const auto s = decodeAmdPm(Bytes(wrong), version);
            assert(s.error == -EMSGSIZE && s.fields.empty());
            ++checked;
        }
        AmdPmOptions scale; scale.hasBclk = true; scale.bclkMHz = 100;
        assert(decodeAmdPm(Bytes(size), version, scale).error == -ENOTSUP);
        assert(decodeAmdPm(Bytes(size), version + 1).error == -ENOTSUP);
        checked += 2;
    }
    const auto shimada = decodeAmdPm(Bytes(2844), 0x730204);
    assert(!shimada.error && std::none_of(shimada.fields.begin(), shimada.fields.end(), [](const AmdPmField &f) { return f.group == GranitePmPolicyPublicationGroup; }));
    const auto binary = file("analysis/fixtures/r7-x870e-b-policy-late-rise.bin");
    const auto good = amdPmJson(decodeAmdPm(Bytes(binary.begin(), binary.end()), versions[0]));
    auto forged = good;
    const auto start = forged.find("\"group\":\"granite_policy_publication\"");
    assert(start != std::string::npos);
    for (const char *key : {"same_boot_verified", "mp5_commit_verified", "acquisition_status_verified", "runtime_write_enabled"}) {
        const auto flag = '"' + std::string(key) + "\":false";
        const auto at = forged.find(flag, start);
        assert(at != std::string::npos);
        forged.replace(at + flag.size() - 5, 5, "true");
    }
    assert(amdPmJson(parseAmdPmCapture(forged)) == good);
    return checked + 2;
}
}

int main() {
    std::cout << oracleCases() << " original publication cases (17 words each), " << encodings()
              << " named binary32 encodings, " << captureBoundaries() << " length/version/provenance cases\n";
}
