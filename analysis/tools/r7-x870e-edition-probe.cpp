// SPDX-License-Identifier: GPL-2.0-only
// Offline bridge. Each input line describes one capture and returns its product fields.
#include "amd_pm.h"
#include "board_panel.h"
#include "bounded_json.h"
#include "json.h"
#include "r7_x870e_d.h"
#include <cerrno>
#include <iostream>

namespace {
using namespace octool::core;
using namespace octool::cli;
using capture_json::Json;

std::vector<std::uint8_t> bytes(const Json &record) {
    const auto &hex = record.at("hex");
    capture_json::check(hex.kind == Json::String && hex.text.size() % 2 == 0, "Expected hex bytes");
    std::vector<std::uint8_t> result;
    for (std::size_t i = 0; i < hex.text.size(); i += 2) {
        const auto hi = capture_json::hexDigit(hex.text[i]);
        const auto lo = capture_json::hexDigit(hex.text[i + 1]);
        capture_json::check(hi < 16 && lo < 16, "Invalid hex byte");
        result.push_back(static_cast<std::uint8_t>(hi * 16 + lo));
    }
    return result;
}

std::string panel(const Json &record) {
    const auto result = decodeBoardPanelCapture(record.at("capture").text);
    if (result.error) return object({{"rejected", "true"}, {"detail", quote(result.detail)},
                                     {"published_fields", std::to_string(result.fields.size())}});
    Fields fields;
    for (const auto &field : result.fields) fields.emplace_back(field.control, quote(field.raw));
    return object(fields);
}

std::string pm(const Json &record) {
    const auto snapshot = parseAmdPmCapture(record.at("capture").text);
    return amdPmJson(snapshot);
}

std::string timedReader(const Json &record) {
    const auto raw = bytes(record);
    const auto version = capture_json::uint(record.at("version"), UINT32_MAX);
    const auto failAt = capture_json::uint(record.at("fail_at"), 4);
    std::vector<std::string> reads;
    const auto result = readAmdPmDriver([&](const std::string &leaf, std::vector<std::uint8_t> &out, std::size_t limit) {
        reads.push_back(quote(leaf));
        if (reads.size() - 1 == failAt) return -ETIMEDOUT;
        out.clear();
        if (leaf == "pm_table") out = raw;
        else {
            capture_json::check(leaf == "pm_table_version" || leaf == "pm_table_size", "Unexpected mock PM input");
            const auto value = leaf == "pm_table_version" ? version : static_cast<unsigned>(raw.size());
            for (unsigned shift = 0; shift < 32; shift += 8) out.push_back(static_cast<std::uint8_t>(value >> shift));
        }
        capture_json::check(out.size() <= limit, "Mock PM input exceeds the requested size");
        return 0;
    });
    return object({{"timed_out", boolean(result.snapshot.error == -ETIMEDOUT)}, {"reads", array(reads)},
        {"table_attempted", boolean(result.tableReadAttempted)}, {"published_fields", std::to_string(result.snapshot.fields.size())},
        {"published_bytes", std::to_string(result.snapshot.raw.size())}});
}

std::string hob(const Json &record) {
    const auto selection = inspectGraniteHobLookups(bytes(record));
    return object({{"rejected", boolean(selection.error != 0)}, {"captured", std::to_string(selection.capturedBytes)},
        {"published_core", boolean(selection.coreStatus.valid)},
        {"published_descriptor", boolean(selection.descriptor.capturedBytes != 0)},
        {"lookup", graniteHobLookupsJson(selection)}});
}
}

int main() {
    std::string line;
    while (std::getline(std::cin, line)) {
        try {
            const auto record = capture_json::Parser(line).parse();
            const auto &kind = record.at("kind").text;
            std::string output;
            if (kind == "menu" || kind == "board") output = panel(record);
            else if (kind == "pm") output = pm(record);
            else if (kind == "hob") output = hob(record);
            else if (kind == "reader_timeout") output = timedReader(record);
            else return 2;
            std::cout << output << '\n';
        } catch (const std::invalid_argument &error) {
            std::cout << object({{"rejected", "true"}, {"detail", quote(error.what())}}) << '\n';
        }
    }
    return std::cin.bad() || !std::cout ? 1 : 0;
}
