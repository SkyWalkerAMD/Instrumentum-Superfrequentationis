// SPDX-License-Identifier: GPL-2.0-only
#include "r6_w790_a.h"
#include "board_qt_number.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <set>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using Words = std::array<unsigned, 6>;

const char *const rails[] = {"VCore", "FIVRA", "FAON", "EHV"};
const char *const titles[] = {"VMin (mV)", "VMax (mV)", "Gamer LL Override MOhms",
                             "IOut Scale", "Temp Scale", "DVID Slew Up", "DVID Slew Down"};
const unsigned commands[] = {0x2b, 0x24, 7, 1, 2, 5};
const int maximumIndex[] = {3, 1, 15, 15};
const char *const buttons[] = {"pushButton", "pushButton_2", "pushButton_4", "pushButton_3"};
const char *const controls[4][7] = {
    {"lineEdit", "lineEdit_2", "lineEdit_3", "comboBox", "comboBox_2", "comboBox_3", "comboBox_4"},
    {"lineEdit_4", "lineEdit_5", "lineEdit_6", "comboBox_5", "comboBox_6", "comboBox_7", "comboBox_8"},
    {"lineEdit_10", "lineEdit_11", "lineEdit_12", "comboBox_13", "comboBox_14", "comboBox_15", "comboBox_16"},
    {"lineEdit_7", "lineEdit_8", "lineEdit_9", "comboBox_9", "comboBox_10", "comboBox_11", "comboBox_12"}
};

int signedInteger(const Json &node) {
    check(node.kind == Json::Number && !node.text.empty(), "Expected a signed W790 integer");
    if (node.text.front() != '-') return static_cast<int>(uint(node, 2147483647u));
    Json magnitude = node;
    magnitude.text.erase(0, 1);
    const unsigned value = uint(magnitude, 2147483648u);
    return value == 2147483648u ? std::numeric_limits<int>::min() : -static_cast<int>(value);
}

int truncatedInt(double value) {
    const double whole = std::trunc(value);
    // x86 CVTTSD2SI / CVTTSS2SI r32 produce INT_MIN on masked invalid operations.
    return whole >= -2147483648.0 && whole <= 2147483647.0
         ? static_cast<int>(whole) : std::numeric_limits<int>::min();
}

struct PageDevice {
    unsigned address, selected, selector;
    int exponent;
    std::array<Words, 2> pages{};
    std::array<unsigned, 2> retainedReplies{};
};

std::size_t blockField(unsigned selector) {
    return static_cast<std::size_t>(std::find(commands + 2, commands + 6, selector) - commands);
}

PageDevice readDevice(const Json &in, unsigned address) {
    check(in.kind == Json::Object && in.members.size() == (in.has("retained_replies") ? 6u : 5u),
          "Expected a W790 page device");
    PageDevice dev{};
    dev.address = uint(in.at("address"), 255);
    check(dev.address == address, "Wrong W790 standalone VRM address");
    dev.selected = uint(in.at("selected_page"), 1);
    dev.selector = uint(in.at("selector"), 255);
    dev.exponent = signedInteger(in.at("exponent"));
    const auto &pages = in.at("pages");
    check(pages.kind == Json::Array && pages.items.size() == 2, "Expected both VRM pages");
    for (std::size_t p = 0; p < 2; ++p) {
        const auto &page = pages.items[p];
        check(page.kind == Json::Array && page.items.size() == 6,
              "Expected VMin, VMax, load line, IOut, Temp and DVID words");
        for (std::size_t i = 0; i < 6; ++i) dev.pages[p][i] = uint(page.items[i], 65535);
    }
    if (in.has("retained_replies")) {
        const auto &words = in.at("retained_replies");
        check(words.kind == Json::Array && words.items.size() == 2, "Expected one retained reply per page");
        for (std::size_t p = 0; p < 2; ++p) dev.retainedReplies[p] = uint(words.items[p], 65535);
    } else {
        check(blockField(dev.selector) < 6, "A different retained CD selector requires captured reply words");
    }
    return dev;
}

struct Row {
    std::array<std::string, 3> edits;
    std::array<int, 4> combos{};
};

std::array<Row, 4> readRows(const Json &in) {
    check(in.kind == Json::Array && in.items.size() == 4, "Expected four W790 dialog rows");
    std::array<Row, 4> rows;
    for (std::size_t r = 0; r < rows.size(); ++r) {
        const auto &row = in.items[r];
        check(row.kind == Json::Array && row.items.size() == 7, "Expected seven W790 row controls");
        for (std::size_t i = 0; i < 3; ++i) {
            check(row.items[i].kind == Json::String, "Expected W790 line edit text");
            rows[r].edits[i] = row.items[i].text;
        }
        for (std::size_t i = 0; i < 4; ++i) rows[r].combos[i] = signedInteger(row.items[i + 3]);
    }
    return rows;
}

void editRow(Row &form, unsigned row, BoardPanelResult &result,
             const std::map<std::string, std::string> *overrides) {
    std::size_t used = 0;
    for (unsigned i = 0; i < 7; ++i) {
        const char *control = controls[row][i];
        const std::string *replacement = nullptr;
        if (overrides) {
            const auto item = overrides->find(control);
            if (item != overrides->end()) { replacement = &item->second; ++used; }
        }
        if (i < 3) {
            if (replacement) form.edits[i] = *replacement;
            result.panelTextEdits.push_back({control, titles[i], form.edits[i]});
        } else {
            const auto j = i - 3;
            if (replacement) {
                int choice = -1;
                while (choice <= maximumIndex[j] && std::to_string(choice) != *replacement) ++choice;
                check(choice <= maximumIndex[j], "W790 combo override is outside the original list");
                form.combos[j] = choice;
            }
            result.panelTextEdits.push_back({control, titles[i], std::to_string(form.combos[j]), maximumIndex[j]});
        }
    }
    check(!overrides || used == overrides->size(), "Control does not belong to the selected W790 button");
}

struct Transfers {
    std::set<unsigned> rejectSelect, rejectBlock, rejectWord;
    unsigned missingWord = 8, lengthIndex = 16, length = 4;
};

std::set<unsigned> indices(const Json &in, unsigned last) {
    check(in.kind == Json::Array, "Expected an array of W790 transfer indices");
    std::set<unsigned> set;
    for (const auto &value : in.items)
        check(set.insert(uint(value, last)).second, "Duplicate W790 transfer refusal");
    return set;
}

Transfers readTransfers(const Json &in) {
    check(in.kind == Json::Object, "Expected W790 transfer observations");
    Transfers rules;
    for (const auto &item : in.members) {
        if (item.first == "reject_select") rules.rejectSelect = indices(item.second, 9);
        else if (item.first == "reject_block") rules.rejectBlock = indices(item.second, 19);
        else if (item.first == "reject_word") rules.rejectWord = indices(item.second, 1);
        else if (item.first == "missing_word") rules.missingWord = uint(item.second, 7);
        else if (item.first == "reply_length") {
            check(item.second.kind == Json::Object && item.second.members.size() == 2, "Expected CD reply index and length");
            rules.lengthIndex = uint(item.second.at("index"), 15);
            rules.length = uint(item.second.at("length"), 65535);
        } else throw std::invalid_argument("Unknown W790 transfer observation");
    }
    return rules;
}

struct Dialog {
    std::array<PageDevice, 2> devices;
    std::array<Row, 4> rows;
    Transfers transfers;
    std::string trace, outcome;
    unsigned pageWrites = 0, sends = 0, wordWrites = 0, wordReads = 0, replies = 0, gate = 2, published = 0;

    Dialog(const Json &input, const Json &chips) : devices{{readDevice(chips.items[0], 0xbe),
        readDevice(chips.items[1], 0xbc)}}, rows(readRows(input.at("rows"))),
        transfers(input.has("transfers") ? readTransfers(input.at("transfers")) : Transfers{}),
        outcome("returned") {}

    void event(const std::string &name, std::initializer_list<unsigned> values = {}) {
        if (!trace.empty()) trace += '\n';
        trace += name;
        for (unsigned value : values) trace += " " + std::to_string(value);
    }

    void setGate(unsigned value) { gate = value; event("gate", {value}); }

    void select(PageDevice &chip, unsigned requested) {
        const bool accepted = !transfers.rejectSelect.count(pageWrites++);
        if (accepted) chip.selected = requested;
        event("page", {chip.address, requested, static_cast<unsigned>(accepted), chip.selected});
    }

    void send(PageDevice &chip, unsigned op, std::size_t field, unsigned word) {
        const bool accepted = !transfers.rejectBlock.count(sends++);
        const unsigned id = commands[field];
        event("cd", {chip.address, chip.selected, op, id, word, static_cast<unsigned>(accepted)});
        if (accepted) {
            if (op == 1) chip.pages[chip.selected][field] = word;
            else chip.selector = id;
        }
    }

    void writeField(PageDevice &chip, unsigned page, std::size_t i, unsigned word) {
        setGate(0);
        select(chip, page);
        if (i < 2) {
            const bool accepted = !transfers.rejectWord.count(wordWrites++);
            if (accepted) chip.pages[chip.selected][i] = word;
            event("write_word", {chip.address, chip.selected, commands[i], word, static_cast<unsigned>(accepted)});
        } else send(chip, 1, i, word);
        setGate(2);
    }

    void apply(unsigned r, BoardPanelResult &out) {
        const auto &form = rows[r];
        auto &chip = devices[r / 2];
        const unsigned page = r % 2;
        for (unsigned i = 0; i < 3; ++i) {
            if (form.edits[i].empty()) continue;
            int value;
            if (i < 2) {
                // QString::toUInt is followed by a signed CVTSI2SS in the original writers.
                const auto n = boardQtEditNumber(form.edits[i], false);
                const float volts = static_cast<float>(n <= 2147483647 ? n : n - INT64_C(4294967296)) / 1000.0f;
                value = truncatedInt(volts / std::ldexp(1.0f, chip.exponent));
            } else {
                // legacy_quirk w790_dialog_negative_loadline_wraps_to_u16: the upper clamp
                // precedes CVTTSD2SI; a negative result still contributes its low 16 bits.
                const double ll = boardQtToDouble(form.edits[i]);
                value = ll > 19.98 ? 0x3fe : truncatedInt(ll * 256.0 / 5.0);
            }
            // legacy_quirk nonempty_invalid_edit_writes_zero: an invalid but nonempty edit executes the writer.
            writeField(chip, page, i, static_cast<std::uint16_t>(value));
        }
        // legacy_quirk w790_dialog_unselected_scale_writes_ffff: only the upper bound is checked.
        writeField(chip, page, 3, static_cast<std::uint16_t>(std::min(form.combos[0], 3)));
        writeField(chip, page, 4, static_cast<std::uint16_t>(std::min(form.combos[1], 1)));
        const unsigned up = static_cast<unsigned>(form.combos[2]) & 15u;
        const unsigned down = static_cast<unsigned>(form.combos[3]) & 15u;
        writeField(chip, page, 5, up | (down << 4));
        // legacy_quirk applied_after_discard: this modal precedes refresh even when all writes were refused.
        out.fields.emplace_back(buttons[r], "Write", "", "Applied!");
        event("notice Write Applied!");
    }

    bool readPage(PageDevice &chip, unsigned page, Words &values) {
        select(chip, page);
        for (std::size_t i = 0; i < 2; ++i) {
            if (wordReads == transfers.missingWord) {
                event("waiting_word", {chip.address, chip.selected, commands[i]});
                outcome = "waiting-word";
                return false;
            }
            ++wordReads;
            event("read_word", {chip.address, chip.selected, commands[i]});
            values[i] = chip.pages[chip.selected][i];
        }
        for (std::size_t i = 2; i < 6; ++i) {
            send(chip, 0, i, 0);
            const auto routed = blockField(chip.selector);
            const unsigned value = routed < 6 ? chip.pages[chip.selected][routed] : chip.retainedReplies[chip.selected];
            const unsigned length = replies++ == transfers.lengthIndex ? transfers.length : 4;
            event("reply", {chip.address, chip.selected, chip.selector, length,
                            length >= 4 ? value : length == 3 ? value & 255u : 0u});
            if (length < 4) { outcome = "short-block"; return false; }
            values[i] = value;
        }
        return true;
    }

    Row decoded(const Words &w, unsigned page) const {
        Row row;
        const float scale = std::ldexp(1.0f, devices[0].exponent);
        for (std::size_t i = 0; i < 2; ++i)
            row.edits[i] = std::to_string(truncatedInt((static_cast<float>(w[i]) * scale) * 1000.0f));
        row.edits[2] = boardQtNumber(std::min(19.98, w[2] * 5.0 / 256.0));
        // legacy_quirk w790_dialog_page0_dvid_uses_temp_word: the page-zero setter
        // extracts both nibbles from the temperature slot (vector index 4).
        const unsigned slew = w[page == 0 ? 4 : 5];
        row.combos = {{static_cast<int>(w[3]), static_cast<int>(w[4]),
                       static_cast<int>(slew & 15u), static_cast<int>((slew >> 4) & 15u)}};
        return row;
    }

    void refresh() {
        event("refresh");
        std::array<Words, 2> first{};
        for (unsigned n = 0; n < devices.size(); ++n) {
            auto &chip = devices[n];
            std::array<Words, 2> words{};
            setGate(0);
            for (unsigned page = 0; page < 2; ++page)
                if (!readPage(chip, page, words[page])) return;
            setGate(2);
            if (n == 0) first = words;
            // legacy_quirk w790_dialog_bc_rows_display_be: 0xbc must finish its real
            // transactions before its setters run. Those setters reuse all seven BE values.
            for (unsigned page = 0; page < 2; ++page) rows[2 * n + page] = decoded(first[page], page);
            for (unsigned i = 0; i < 4; ++i)
                for (unsigned r = 2 * n; r < 2 * n + 2; ++r)
                    event(std::string("set_index ") + controls[r][i + 3], {static_cast<unsigned>(rows[r].combos[i])});
            for (unsigned r = 2 * n; r < 2 * n + 2; ++r)
                for (unsigned i = 0; i < 3; ++i) event(std::string("set_text ") + controls[r][i] + " " + rows[r].edits[i]);
            published += 2;
        }
    }
};

} // namespace

std::string w790VrmChoiceText(std::size_t choice, int index) {
    if (choice >= 4 || index < 0 || index > maximumIndex[choice]) return {};
    if (choice == 0) return std::to_string(100 - 25 * index) + "%";
    if (choice == 1) return std::to_string(100 - 50 * index) + "%";
    if (choice == 2) return boardQtNumber((index + 1) * 2.5) + "mV/uS";
    return index == 0 ? "Same as Up" : boardQtNumber(index * 0.25) + " of Up";
}

void decodeR6W790A(const Json &inputs, BoardPanelResult &result,
                   const std::map<std::string, std::string> *overrides) {
    const bool apply = result.action == "vrm-loadline-apply";
    check(result.board == "w790" && (apply || result.action == "vrm-loadline-refresh"),
          "Expected an independent W790 VRM Apply or refresh");
    check(apply || !overrides, "W790 standalone refresh has no editable button");
    const std::size_t expected = (apply ? 4u : 3u) + (inputs.has("transfers") ? 1u : 0u);
    check(inputs.kind == Json::Object && inputs.members.size() == expected, "Unexpected W790 dialog capture fields");
    const auto &build = inputs.at("source_build");
    check(build.kind == Json::String && (build.text == "linux-1506" || build.text == "windows-1506"),
          "Expected an original W790 software build");
    const auto &chips = inputs.at("devices");
    check(chips.kind == Json::Array && chips.items.size() == 2, "Expected separate 0xbe and 0xbc devices");
    Dialog dialog(inputs, chips);
    result.panel = "w790_vrm_module";
    if (apply) {
        const unsigned r = uint(inputs.at("row"), 3);
        editRow(dialog.rows[r], r, result, overrides);
        dialog.apply(r, result);
    }
    dialog.refresh();
    for (unsigned r = 0; r < dialog.rows.size(); ++r) {
        const auto &row = dialog.rows[r];
        const auto &words = dialog.devices[r / 2].pages[r % 2];
        std::string rawWords;
        for (const auto value : words) {
            if (!rawWords.empty()) rawWords += ',';
            rawWords += std::to_string(value);
        }
        result.fields.emplace_back("device_row_" + std::to_string(r), rails[r], rawWords,
                                   "VMin, VMax, load line, IOut, Temp, DVID words");
        for (unsigned i = 0; i < 7; ++i) {
            const std::string caption = std::string(rails[r]) + " / " + titles[i];
            const std::string raw = i < 3 ? row.edits[i] : std::to_string(row.combos[i - 3]);
            result.fields.emplace_back(controls[r][i], caption, raw,
                                       i < 3 ? raw : w790VrmChoiceText(i - 3, row.combos[i - 3]));
        }
    }
    result.fields.emplace_back("vrm_refresh_state", "Refresh", dialog.outcome,
                               std::to_string(dialog.published) + " of 4 rows updated");
    result.fields.emplace_back("vrm_gate", "EC bank 4 register 0", std::to_string(dialog.gate), "");
    result.fields.emplace_back("vrm_reply_count", "CD block replies", std::to_string(dialog.replies), "");
    result.fields.emplace_back("vrm_trace", "Original dialog transaction order", dialog.trace,
                               "Page, word and CD accesses in call order");
    result.detail = dialog.outcome == "returned" ? "Both devices returned and all four rows were published."
        : "Refresh stopped before the current device restored the EC gate or published its two rows.";
}
} }
