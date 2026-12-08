// SPDX-License-Identifier: GPL-2.0-only
// Offline stream probe for check-r7-x870e-state.py, linked with octool_core and cli/json.cpp.
#include "amd_pm.h"
#include "board_panel.h"
#include "bounded_json.h"
#include "json.h"
#include "r7_x870e_b.h"
#include "r7_x870e_d.h"
#include <cerrno>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace octool::core;
namespace json = octool::cli;

const char *status(int code) {
    if (!code) return "ok";
    if (code == -EINVAL) return "invalid";
    if (code == -EDOM) return "nonfinite";
    if (code == -EMSGSIZE) return "length";
    if (code == -ENOTSUP) return "unsupported";
    if (code == -EFBIG) return "too_large";
    throw std::runtime_error("Unexpected product error " + std::to_string(code));
}

std::string board(const std::string &capture, bool edit) {
    const auto out = edit ? simulateBoardPanelEdit(capture, {{"record_index", "2"}}) :
                            decodeBoardPanelCapture(capture);
    json::Fields fields;
    for (const auto &field : out.fields) fields.emplace_back(field.control, json::quote(field.raw));
    return json::object({{"status", json::quote(status(out.error))}, {"fields", json::object(fields)},
                         {"editors", std::to_string(out.panelTextEdits.size())}});
}

std::string policy(const AmdPmSnapshot &snapshot) {
    json::Fields words;
    for (const auto &f : snapshot.fields) {
        if (f.group != GranitePmPolicyPublicationGroup) continue;
        auto entry = json::object({{"word", std::to_string(f.raw)}, {"status", json::quote(status(f.error))},
            {"value", f.error ? "null" : json::number(f.value)}, {"unit", json::quote(f.unit)},
            {"unit_evidence", json::quote(f.unitEvidence)}, {"kind", json::quote(f.producerKind)},
            {"scaled", json::boolean(f.scaled)}, {"source", std::to_string(f.producerSourceAddress)}});
        entry.pop_back();
        entry += granitePmPolicyPublicationMetadataJson(f) + '}';
        words.emplace_back(std::to_string(f.offset / 4), entry);
    }
    return json::object(words);
}

std::string pm(char mode, const std::string &capture) {
    const auto out = parseAmdPmCapture(capture);
    if (mode == 'E') return amdPmJson(out);
    json::Fields fields = {{"status", json::quote(status(out.error))}, {"bytes", std::to_string(out.raw.size())}};
    if (mode == 'B') {
        fields.emplace_back("policy", policy(out));
        fields.emplace_back("common", granitePmCommonWordsJson(out.commonServiceWords));
    } else {
        const auto &rates = out.counterRatesComparison;
        fields.emplace_back("rates", rates.resultJson.empty() ? "null" : rates.resultJson);
        json::Fields units;
        for (const auto &f : out.firmwareCores) {
            if (f.row == 4 || f.row == 12) units.emplace_back(std::to_string(f.offset), json::quote(f.unit));
        }
        for (const auto &f : out.firmwareCcds) {
            if (f.row == 6) units.emplace_back(std::to_string(f.offset), json::quote(f.unit));
        }
        fields.emplace_back("units", json::object(units));
    }
    return json::object(fields);
}

std::string hob(const std::string &hex) {
    std::vector<std::uint8_t> bytes;
    if (hex.size() % 2) throw std::runtime_error("Probe input has an incomplete byte");
    bytes.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const auto high = capture_json::hexDigit(hex[i]), low = capture_json::hexDigit(hex[i + 1]);
        if (high >= 16 || low >= 16) throw std::runtime_error("Probe input is not hexadecimal");
        bytes.push_back(static_cast<std::uint8_t>(16 * high + low));
    }
    const auto r = inspectGraniteHobLookups(bytes);
    return json::object({{"status", json::quote(status(r.error))}, {"lookups", graniteHobLookupsJson(r)},
        {"captured", std::to_string(r.capturedBytes)}, {"core_selected", json::boolean(r.coreStatus.valid)},
        {"descriptor_bytes", std::to_string(r.descriptor.capturedBytes)},
        {"core_guid_count", std::to_string(r.coreGuidOffsets.size())},
        {"descriptor_guid_count", std::to_string(r.descriptorGuidOffsets.size())}});
}
}

int main() {
    std::ios_base::sync_with_stdio(false);
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.size() < 2 || line[1] != '\t') return 2;
        const char mode = line[0];
        const auto input = line.substr(2);
        if (mode == 'A' || mode == 'X') std::cout << board(input, mode == 'X');
        else if (mode == 'B' || mode == 'C' || mode == 'E') std::cout << pm(mode, input);
        else if (mode == 'D') std::cout << hob(input);
        else return 2;
        std::cout << '\n';
    }
    return std::cin.bad() ? 1 : 0;
}
