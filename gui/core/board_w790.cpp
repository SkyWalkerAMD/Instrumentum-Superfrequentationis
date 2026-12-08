// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "board_clock_generator.h"
#include "board_ec.h"
#include "board_qt_integer.h"

#include <algorithm>
#include <array>
#include <iomanip>
#include <locale>
#include <sstream>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;

void checkEcControlWrite(const Json &request, unsigned value) {
    check(request.kind == Json::Object && request.members.size() == 4 &&
          capture_json::equals(request.at("op"), Json::String, "write-ec") &&
          capture_json::uint(request.at("register"), 255) == 0 &&
          capture_json::uint(request.at("bank"), 255) == 4 &&
          capture_json::uint(request.at("value"), 255) == value,
          "Expected the W790 EC stop/start write at register 0, bank 4");
}

unsigned loadlineBusValue(const Json &request, const char *operation, unsigned device,
                          unsigned command, unsigned max) {
    check(request.kind == Json::Object && request.members.size() == 4 &&
          capture_json::equals(request.at("op"), Json::String, operation) &&
          capture_json::uint(request.at("address"), 255) == device &&
          capture_json::uint(request.at("command"), 255) == command && request.has("value"),
          "Expected the selected W790 controller, operation and command");
    return capture_json::uint(request.at("value"), max);
}

struct LoadlineField {
    const char *control;
    const char *name;
    unsigned page;
    const char *wordSource;
    const std::array<unsigned, 7> &thresholds;
};

// Each original reader uses unsigned strict JA. Equality advances one level.
const std::array<unsigned, 7> vcoreBounds{{0xc88b, 0xc86b, 0xc85d, 0xc84c, 0xc83f, 0xc829, 0xc814}};
const std::array<unsigned, 7> fivraBounds{{0xc87f, 0xc858, 0xc849, 0xc83a, 0xc82a, 0xc81b, 0xc80c}};
const std::array<unsigned, 7> faonEhvBounds{{0xc999, 0xc972, 0xc932, 0xc8f5, 0xc8b7, 0xc87a, 0xc83c}};
const std::array<LoadlineField, 2> vcoreFivra{{
    {"label_24", "VCore LL", 0, "0xbe[0x28]", vcoreBounds},
    {"label_25", "FIVRA LL", 0, "0xbe[0x28]", fivraBounds}
}};
const std::array<LoadlineField, 2> faonEhv{{
    {"label_44", "FAON LL", 0, "0xbc/page0[0x28]", faonEhvBounds},
    {"label_45", "EHV LL", 1, "0xbc/page1[0x28]", faonEhvBounds}
}};

std::string rawWord(const LoadlineField &field, unsigned word) {
    std::ostringstream raw;
    raw.imbue(std::locale::classic());
    raw << field.wordSource << "=0x" << std::hex << std::setfill('0') << std::setw(4) << word;
    return raw.str();
}

void addLoadlineField(const LoadlineField &field, unsigned word, BoardPanelResult &result) {
    unsigned level = 1;
    for (unsigned bound : field.thresholds) {
        if (word > bound) break;
        ++level;
    }
    result.fields.emplace_back(field.control, field.name, rawWord(field, word), std::to_string(level));
}

void decodeLoadlineRefresh(const Json &inputs, unsigned device, const std::array<LoadlineField, 2> &fields,
                           BoardPanelResult &result) {
    const auto &transactions = inputs.at("transactions");
    check(transactions.kind == Json::Array && transactions.items.size() == 8,
          "Expected two W790 loadline reads, each with EC stop, page select, word read and EC start");
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const std::size_t start = i * 4;
        checkEcControlWrite(transactions.items[start], 0);
        check(loadlineBusValue(transactions.items[start + 1], "write-byte", device, 0, 255) == fields[i].page,
              "Unexpected W790 loadline page");
        const unsigned word = loadlineBusValue(transactions.items[start + 2], "read-word", device, 0x28, 65535);
        checkEcControlWrite(transactions.items[start + 3], 2);
        addLoadlineField(fields[i], word, result);
    }
}

const char *const loadlineEdits[] = {"lineEdit_20", "lineEdit_21"};

std::string rawF2(const std::array<unsigned, 20> &block) {
    std::ostringstream raw;
    raw.imbue(std::locale::classic());
    raw << "0xbc/page0[0xf2]=" << std::hex << std::setfill('0');
    for (unsigned byte : block) raw << std::setw(2) << byte;
    return raw.str();
}

// The original second Apply also visits unrelated controls. They stay empty in
// this projection. These two edits share one simulated, page-selected device.
class Vrm1528Loadline {
    const Json &device;
    std::array<unsigned, 2> words;
    unsigned page = 0;
    std::string selections;

    void selectPage(unsigned next) {
        if (!selections.empty()) selections += ',';
        selections += std::to_string(next);
        page = next;
    }
    bool accepts(const char *key) const {
        if (!device.has(key)) return true;
        const auto &value = device.at(key);
        check(value.kind == Json::Boolean, "Expected a Boolean W790 simulated write outcome");
        return value.text == "true";
    }
    void patchFaonBlock(BoardPanelResult &result) const {
        const auto &reply = device.at("f2");
        std::array<unsigned, 20> block;
        check(reply.kind == Json::Array && reply.items.size() == block.size(),
              "FAON LL requires all 20 simulated bytes of the F2 block");
        for (std::size_t i = 0; i < block.size(); ++i)
            block[i] = capture_json::uint(reply.items[i], 255);
        result.fields.emplace_back(loadlineEdits[0], "FAON LL F2 block read", rawF2(block), "Read in simulation");
        const unsigned patch[] = {0x60, 0x70, 0x60, 0xaa};
        std::copy(patch, patch + 4, block.begin() + 10);
        result.fields.emplace_back(loadlineEdits[0], "FAON LL F2 block write", rawF2(block),
            accepts("accepts_faon_block") ? "Accepted by simulation" : "Rejected by simulation");
    }

public:
    explicit Vrm1528Loadline(const Json &capture) : device(capture) {
        check(capture_json::uint(device.at("address"), 255) == 0xbc, "Expected W790 vrm1528 address 0xbc");
        const auto &read = device.at("page_words");
        check(read.kind == Json::Array && read.items.size() == words.size(),
              "Expected two W790 page words, in page 0 and page 1 order");
        for (std::size_t i = 0; i < words.size(); ++i)
            words[i] = capture_json::uint(read.items[i], 65535);
    }

    void apply(unsigned channel, const std::string &text, BoardPanelResult &result) {
        if (text.empty()) return;
        selections.clear();
        selectPage(channel);
        if (channel == 0) patchFaonBlock(result);
        // wr_ll2 initially selects page 1, then explicitly selects page 0
        // again immediately before issuing the 0x28 word write.
        selectPage(0);
        static const unsigned levelWords[] = {0xc99a, 0xc973, 0xc933, 0xc8f6, 0xc8b8, 0xc87b, 0xc83d, 0xc800};
        const auto word = levelWords[boardQtLoadlineLevel(text) - 1];
        const bool accepted = accepts(channel == 0 ? "accepts_faon_word" : "accepts_ehv_word");
        if (accepted) words[page] = word;
        result.fields.emplace_back(loadlineEdits[channel], std::string(faonEhv[channel].name) + " write",
            "select[" + selections + "] " + rawWord(faonEhv[page], word),
            accepted ? "Accepted by simulation" : "Rejected by simulation");
    }

    void refresh(BoardPanelResult &result) const {
        for (const auto &field : faonEhv) addLoadlineField(field, words[field.page], result);
    }
};

void decodeFaonEhvApply(const Json &inputs, BoardPanelResult &result,
                        const std::map<std::string, std::string> *overrides) {
    const auto &captured = inputs.at("edits");
    check(captured.kind == Json::Object && captured.members.size() == 2, "Expected the two W790 loadline edits");
    std::map<std::string, std::string> edits;
    for (const char *name : loadlineEdits) {
        const auto &edit = captured.at(name);
        check(edit.kind == Json::String, "Expected W790 loadline edit text");
        edits[name] = edit.text;
    }
    if (overrides) for (const auto &entry : *overrides) {
        check(edits.count(entry.first) != 0, "Unknown W790 loadline edit control");
        edits[entry.first] = entry.second;
    }
    Vrm1528Loadline simulation(inputs.at("device"));
    for (unsigned i = 0; i < faonEhv.size(); ++i) simulation.apply(i, edits.at(loadlineEdits[i]), result);
    result.fields.emplace_back("pushButton_2", "Write", "", "Applied!");
    simulation.refresh(result);
    result.w790LoadlineEdits.swap(edits);
}
}

void decodeW790BoardAction(const std::string &action, const capture_json::Json &inputs,
                           BoardPanelResult &result, const std::map<std::string, std::string> *edits) {
    result.panel = "w790_mb";
    if (action == "faon-ehv-loadline-apply") {
        decodeFaonEhvApply(inputs, result, edits);
        return;
    }
    check(!edits, "Editing requires a W790 FAON/EHV loadline Apply capture");
    if (action == "clocks-refresh") {
        decodeBoardClockGeneratorFields(inputs, result);
        return;
    }
    if (action == "loadline-refresh") {
        decodeLoadlineRefresh(inputs, 0xbe, vcoreFivra, result);
        return;
    }
    if (action == "faon-ehv-loadline-refresh") {
        decodeLoadlineRefresh(inputs, 0xbc, faonEhv, result);
        return;
    }
    check(action == "rails-refresh", "Unknown W790 board action");
    // w790_mb::refresh, with one byte for each of the three original QLabels.
    const auto raw = boardEcReadBytes(inputs, {{0x22, 1}, {0x22, 2}, {0x22, 3}});
    struct Label {
        const char *control;
        const char *name;
        int base;
    };
    static const Label labels[] = {
        {"label_13", "PCH_V082", 820},
        {"label_14", "PCH_V105", 1050},
        {"label_16", "VNN Main", 1020}
    };
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const auto &label = labels[i];
        result.fields.push_back({label.control, label.name, std::to_string(raw[i]),
                                 std::to_string(boardEcDisplayValue(label.base, raw[i]))});
    }
}

} }
