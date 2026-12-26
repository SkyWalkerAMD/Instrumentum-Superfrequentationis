// SPDX-License-Identifier: GPL-2.0-only
#include "r7_wrx90_b.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <limits>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Page = std::vector<std::uint8_t>;
using Pages = std::map<std::string, Page>;
const std::size_t pageSize = 256;
const std::size_t gridSize = 17 * (8 + 16 * 10 + 1);

struct Bank { const char *name, *digit; };
const Bank banks[] = {{"initial", "0"}, {"board-control", "2"}, {"tmc-storage", "3"}};

const Bank &namedBank(const Json &name) {
    for (const auto &bank : banks)
        if (capture_json::equals(name, Json::String, bank.name)) return bank;
    throw std::invalid_argument("Expected a named initial, board-control or tmc-storage capture");
}

const Bank &editedBank(const std::string &text) {
    std::size_t start = 0;
    if (text.compare(0, 2, "0x") == 0 || text.compare(0, 2, "0X") == 0) start = 2;
    while (start + 1 < text.size() && text[start] == '0') ++start;
    for (const auto &bank : banks)
        if (text.compare(start, std::string::npos, bank.digit) == 0) return bank;
    throw std::invalid_argument("Bank Hex must select captured bank 0, 2 or 3");
}

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected an RW ECRAM capture object");
    for (const auto &entry : object.members)
        check(std::find(allowed.begin(), allowed.end(), entry.first) != allowed.end(), "Unknown RW ECRAM input");
}

const std::string &boundedText(const Json &value, std::size_t limit) {
    check(value.kind == Json::String && value.text.size() <= limit, "Invalid RW ECRAM widget text");
    return value.text;
}

Page capturePage(const Json &data) {
    const auto &text = boundedText(data, 2 * pageSize);
    check(text.size() % 2 == 0, "Expected complete hexadecimal byte pairs");
    Page bytes;
    bytes.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const auto high = capture_json::hexDigit(text[i]), low = capture_json::hexDigit(text[i + 1]);
        check(high < 16 && low < 16, "Invalid hexadecimal capture byte");
        bytes.push_back(static_cast<std::uint8_t>((high << 4) | low));
    }
    return bytes;
}

const Page &pageFor(const Pages &pages, const Bank &bank) {
    const auto it = pages.find(bank.name);
    check(it != pages.end(), "No snapshot for this named EC bank");
    return it->second;
}

std::string hexPair(unsigned value) {
    static const char digits[] = "0123456789ABCDEF";
    return {digits[value >> 4], digits[value & 15u]};
}

std::string gridText(const Page &page) {
    std::string text(8, ' ');
    text.reserve(gridSize);
    for (unsigned col = 0; col < 16; ++col) text += "        " + hexPair(col);
    text += '\n';
    for (unsigned row = 0; row < pageSize; row += 16) {
        text += hexPair(row) + "      ";
        for (unsigned col = 0; col < 16; ++col) text += "      0x" + hexPair(page[row + col]);
        text += '\n';
    }
    return text;
}

Page windowsBuffer(const Json &sweep, const Pages &pages, BoardPanelResult &result) {
    keys(sweep, {"bank", "prefix", "previous_bank", "previous_hex"});
    const auto &bank = namedBank(sweep.at("bank"));
    const auto &source = pageFor(pages, bank);
    const auto prefix = capture_json::uint(sweep.at("prefix"), 256);
    check(source.size() >= prefix, "Missing captured Windows producer prefix");
    const bool previous = sweep.has("previous_bank");
    check(previous == sweep.has("previous_hex") && (previous || prefix == pageSize),
          "An unfinished Windows sweep requires its previous named front buffer");
    Page front;
    if (previous) {
        const auto &oldBank = namedBank(sweep.at("previous_bank"));
        front = capturePage(sweep.at("previous_hex"));
        check(front.size() == pageSize, "Expected 256 bytes in the previous Windows front buffer");
        result.fields.emplace_back("previous_bank", "Previous buffer bank", oldBank.digit, oldBank.name);
    } else front.resize(pageSize);
    // legacy_quirk rw_ecram_windows_grid_can_mix_bank_captures. The PE worker
    // (0xcb4f90) stores each byte in place. The GUI may request a different bank
    // while it consumes this same buffer (0xcb44d0).
    std::copy_n(source.begin(), prefix, front.begin());
    result.fields.emplace_back("producer_bank", "Bank sampled by the Windows worker", bank.digit, bank.name);
    result.fields.emplace_back("producer_prefix", "Worker bytes copied into the buffer",
                               std::to_string(prefix), std::to_string(prefix));
    return front;
}

void publish(const Page &scan, const std::string &priorGrid, const std::string &vertical,
             const std::string &horizontal, BoardPanelResult &result) {
    auto &fields = result.fields;
    const bool complete = scan.size() == pageSize;
    if (complete) {
        fields.emplace_back("vertical_saved", "Save vertical scrollbar", "QAbstractSlider::value", vertical);
        fields.emplace_back("horizontal_saved", "Save horizontal scrollbar", "QAbstractSlider::value", horizontal);
        fields.emplace_back("textBrowser", "EC RAM grid", "QTextEdit::setText", gridText(scan));
    } else fields.emplace_back("textBrowser", "EC RAM grid", "Previous display", priorGrid);
    const char *scrollSource = complete ? "QAbstractSlider::setValue" : "Previous position";
    fields.emplace_back("vertical_scroll", "Vertical scrollbar", scrollSource, vertical);
    fields.emplace_back("horizontal_scroll", "Horizontal scrollbar", scrollSource, horizontal);
    if (complete) fields.emplace_back("processEvents", "Process events", "QCoreApplication::processEvents", "0");
    fields.emplace_back("grid_published", "Complete grid published", complete ? "true" : "false",
                        complete ? "true" : "false");
}
}

void decodeR7Wrx90B(const Json &input, BoardPanelResult &result,
                    const std::map<std::string, std::string> *overrides) {
    check(result.action == "ecram-bank-view", "Expected the RW ECRAM viewer action");
    keys(input, {"original_os", "bank", "pages", "prior", "linux_cached_bank", "windows_sweep"});
    const auto &os = input.at("original_os");
    const bool windows = capture_json::equals(os, Json::String, "windows");
    check(windows || capture_json::equals(os, Json::String, "linux"), "Expected the Linux or Windows RW ECRAM viewer");
    check(input.has("windows_sweep") == windows && input.has("linux_cached_bank") != windows,
          "The captured read must match the RW ECRAM edition");
    const auto &captured = input.at("pages");
    keys(captured, {"initial", "board-control", "tmc-storage"});
    Pages pages;
    for (const auto &entry : captured.members) pages.emplace(entry.first, capturePage(entry.second));
    const Bank *selected = &namedBank(input.at("bank"));
    pageFor(pages, *selected);
    std::string bankText = selected->digit;
    const auto &prior = input.at("prior");
    keys(prior, {"lineEdit_2", "first_value_armed", "textBrowser", "vertical", "horizontal"});
    std::string value = boundedText(prior.at("lineEdit_2"), BoardPanelCaptureMaxBytes);
    const auto &priorGrid = boundedText(prior.at("textBrowser"), gridSize);
    const auto &gate = prior.at("first_value_armed");
    check(gate.kind == Json::Boolean, "Expected the captured first-value flag");
    const auto scrollMax = static_cast<unsigned>(std::numeric_limits<int>::max());
    const auto vertical = std::to_string(capture_json::uint(prior.at("vertical"), scrollMax));
    const auto horizontal = std::to_string(capture_json::uint(prior.at("horizontal"), scrollMax));
    if (overrides) for (const auto &edit : *overrides) {
        check(edit.second.size() <= BoardPanelCaptureMaxBytes, "RW ECRAM edit exceeds the capture limit");
        if (edit.first == "lineEdit_3") {
            selected = &editedBank(edit.second);
            bankText = edit.second;
        } else if (edit.first == "lineEdit_2") value = edit.second;
        else throw std::invalid_argument("Unknown RW ECRAM edit");
    }
    const auto &selectedPage = pageFor(pages, *selected);
    result.panel = "rw_ecram";
    result.fields.emplace_back("lineEdit_3", "Bank Hex", selected->name, bankText);
    Page scan;
    if (windows) scan = windowsBuffer(input.at("windows_sweep"), pages, result);
    else {
        const auto &cached = namedBank(input.at("linux_cached_bank"));
        result.fields.emplace_back("linux_cached_bank", "Cached bank before and after selection", cached.name, selected->name);
        result.fields.emplace_back("selector_changed", "Change cached bank", cached.digit,
                                   std::string(cached.name) == selected->name ? "false" : "true");
        scan = selectedPage;
    }
    const auto count = std::to_string(scan.size());
    result.fields.emplace_back("scan_bytes", "Bytes consumed by the viewer", count, count);
    // legacy_quirk rw_ecram_first_byte_seeds_value_once. The setter runs on
    // the first available byte, before either original reaches textBrowser.
    const bool seeded = gate.text == "true" && !scan.empty();
    if (seeded) value = hexPair(scan.front());
    result.fields.emplace_back("lineEdit_2", "Value Hex", seeded ? "QLineEdit::setText" : "Previous edit", value);
    result.fields.emplace_back("first_value_armed", "First-value flag", gate.text, seeded ? "false" : gate.text);
    publish(scan, priorGrid, vertical, horizontal, result);
    result.panelTextEdits.emplace_back("lineEdit_3", "Bank Hex", bankText);
    result.panelTextEdits.emplace_back("lineEdit_2", "Value Hex", value);
    result.detail = scan.size() == pageSize ? "Published all 256 captured cells and restored both scrollbar positions." :
                    "The Linux scan ends at byte " + count + ". The previous grid and scrollbar positions remain visible.";
}
} }
