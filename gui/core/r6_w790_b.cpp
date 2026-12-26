// SPDX-License-Identifier: GPL-2.0-only
#include "r6_w790_b.h"
#include "board_qt_integer.h"
#include "bounded_json.h"

#include <algorithm>
#include <array>
#include <set>

namespace octool { namespace core {
namespace {

using capture_json::Json;
using capture_json::check;
using capture_json::uint;

const unsigned maxSteps = 4096; // A bounded capture can end before an extreme ELF loop returns.

std::string text(const Json &value) {
    check(value.kind == Json::String, "Expected W790 MC_VCCD text");
    return value.text;
}

std::set<unsigned> refusalIndices(const Json &source, const char *key) {
    std::set<unsigned> result;
    if (source.has(key)) {
        const auto &values = source.at(key);
        check(values.kind == Json::Array, "Expected W790 MC_VCCD refusal indices");
        for (const auto &item : values.items) {
            const unsigned index = uint(item, 3 * maxSteps + 2);
            check(result.insert(index).second, "Duplicate W790 MC_VCCD refusal index");
        }
    }
    return result;
}

void append(std::string &body, const std::string &item) {
    if (!body.empty()) body += ',';
    body += item;
}

std::string numbers(const std::array<unsigned, 3> &values) {
    return "[" + std::to_string(values[0]) + "," + std::to_string(values[1]) + "," + std::to_string(values[2]) + "]";
}

const char *boolean(bool value) { return value ? "true" : "false"; }

// The two physical pages of the mock vrm1310 retain independent command words.
// Actions are observed at EC transaction boundaries, including interrupted reads.
class Controller {
    enum Register { Control, Voltage, Flags };
    static unsigned command(Register reg) {
        const std::array<unsigned, 3> commands{{0x48, 0x4c, 0x50}};
        return commands[static_cast<unsigned>(reg)];
    }
    unsigned page, gate = 2;
    std::array<std::array<unsigned, 3>, 2> pages{};
    const bool windows, traceRequested;
    const std::set<unsigned> rejectedSelects, rejectedWrites;
    const unsigned shortAt, prefixBytes, stepLimit;
    unsigned selections = 0, reads = 0, writes = 0, stepCount = 0, traceCount = 0;
    std::string trace, steps, transfers, label, status = "returned", parsed = "null";
    bool notice = false;

    void event(const std::string &entry) {
        ++traceCount;
        if (traceRequested) append(trace, "[" + entry + "]");
    }

    void setGate(unsigned value) {
        gate = value;
        event("\"gate\"," + std::to_string(value));
    }

    void select(unsigned requested) {
        const bool accepted = rejectedSelects.count(selections++) == 0;
        if (accepted) page = requested;
        event("\"select\"," + std::to_string(requested) + "," + boolean(accepted) + "," + std::to_string(page));
    }

    std::array<unsigned, 3> &activeWords() { return pages[page == 0x20 ? 0u : 1u]; }

    bool read(Register reg, unsigned &word) {
        const unsigned available = reads++ == shortAt ? prefixBytes : 2u;
        const unsigned backing = activeWords()[static_cast<unsigned>(reg)];
        const unsigned low = backing & 255u;
        if (traceRequested) {
            std::string bytes;
            if (available) bytes = std::to_string(low);
            if (available == 2) append(bytes, std::to_string(backing >> 8));
            // One ready status. ELF reselects bank 0 for the data registers; PE selects once at entry.
            const unsigned banks = windows ? 1u : (available ? 6u : 5u);
            append(transfers, "[196," + std::to_string(command(reg)) + ",9," + std::to_string(banks) + ",[" + bytes + "]]");
        }
        const std::string at = std::to_string(page) + "," + std::to_string(command(reg)) + ",";
        if (available < 2) {
            event("\"short-word\"," + at + (available ? std::to_string(low) : "null"));
            status = available ? "missing_high_byte" : "missing_word";
            return false;
        }
        event("\"read\"," + at + std::to_string(backing));
        word = backing;
        return true;
    }

    void write(Register reg, unsigned value) {
        const bool accepted = rejectedWrites.count(writes++) == 0;
        if (accepted) activeWords()[static_cast<unsigned>(reg)] = value;
        event("\"write\"," + std::to_string(page) + "," + std::to_string(command(reg)) + ","
              + std::to_string(value) + "," + boolean(accepted));
    }

    bool readVoltage(unsigned &value) {
        setGate(0);
        select(0x20);
        unsigned word = 0;
        if (!read(Voltage, word)) return false;
        setGate(2);
        value = 1100 + (word >> 6) * 5 / 4;
        return true;
    }

    bool step(std::int64_t value) {
        if (stepCount == stepLimit) {
            status = "step_observation_limit";
            event("\"next-step\"," + std::to_string(value));
            return false;
        }
        ++stepCount;
        append(steps, std::to_string(value));
        event("\"step\"," + std::to_string(value));
        setGate(0);
        select(0x20);
        write(Control, 0x0fc4);
        select(0x2f);
        unsigned flags = 0;
        if (!read(Flags, flags)) return false;
        write(Flags, (flags & 0xff3fu) | 0x40u);
        select(0x20);
        // legacy_quirk w790_mc_vccd_below_base_wraps_encoded_word.
        // Both writers truncate the signed quotient before packing its low ten bits.
        const auto code = (value - 1100) * 4 / 5;
        write(Voltage, (static_cast<std::uint32_t>(code) & 0x3ffu) << 6);
        setGate(2);
        return true;
    }

public:
    Controller(const Json &in, const Json &device, bool isWindows, bool captureTrace)
        : page(uint(device.at("initial_page"), 255)), windows(isWindows), traceRequested(captureTrace),
          rejectedSelects(refusalIndices(device, "reject_select")), rejectedWrites(refusalIndices(device, "reject_write")),
          shortAt(device.has("short_at") ? uint(device.at("short_at"), maxSteps + 2) : maxSteps + 3),
          prefixBytes(device.has("prefix_bytes") ? uint(device.at("prefix_bytes"), 1) : 1u),
          stepLimit(in.has("step_limit") ? uint(in.at("step_limit"), maxSteps) : 256u),
          label(in.has("prior_label") ? text(in.at("prior_label")) : "") {
        check(uint(device.at("address"), 255) == 0xc4 && (page == 0x20 || page == 0x2f),
              "Expected W790 vrm1310 at 0xc4 on page 0x20 or 0x2f");
        check(!device.has("prefix_bytes") || device.has("short_at"), "MC_VCCD partial word needs a read index");
        const auto &values = device.at("page_words");
        check(values.kind == Json::Array && values.items.size() == 2, "Expected W790 MC_VCCD page words");
        for (std::size_t p = 0; p < pages.size(); ++p) {
            const auto &row = values.items[p];
            check(row.kind == Json::Array && row.items.size() == 3, "Expected MC_VCCD words 0x48, 0x4c and 0x50");
            for (std::size_t j = 0; j < pages[p].size(); ++j) pages[p][j] = uint(row.items[j], 65535);
        }
    }

    void run(bool apply, const std::string &edit) {
        if (apply && !edit.empty()) {
            const auto number = boardQtEditNumber(edit, false);
            parsed = std::to_string(number);
            // legacy_quirk w790_mc_vccd_linux_signed_target_windows_clamps_1800.
            const auto target = windows ? std::min<std::int64_t>(1800, number)
                : (number >= INT64_C(2147483648) ? number - INT64_C(4294967296) : number);
            unsigned initial = 0;
            if (!readVoltage(initial)) return;
            std::int64_t value = initial;
            const bool up = value < target;
            // legacy_quirk w790_mc_vccd_open_loop_steps_cross_target.
            // Advance the local counter by ten even when an earlier device write was refused.
            while (up ? value < target : value > target) {
                value += up ? 10 : -10;
                if (!step(value)) return;
            }
        }
        if (apply) {
            notice = true;
            event("\"notice\",\"Write\",\"Applied!\"");
        }
        unsigned refreshed = 0;
        if (readVoltage(refreshed)) {
            label = std::to_string(refreshed);
            event("\"label_12\",\"" + label + "\"");
        }
    }

    void publish(BoardPanelResult &result) const {
        result.fields.emplace_back("label_12", "MC_VCCD", "vrm1310 0xc4, page 0x20, word 0x4c", label);
        if (notice) result.fields.emplace_back("pushButton", "Write", "QMessageBox::information", "Applied!");
        result.fields.emplace_back("mc_vccd_state", "Capture state", "Original Apply / refresh", status);
        result.fields.emplace_back("mc_vccd_number", "Unsigned edit", parsed, parsed);
        result.fields.emplace_back("mc_vccd_steps", "Requested steps", "[" + steps + "]", std::to_string(stepCount));
        result.fields.emplace_back("mc_vccd_io", "Page selects, word reads and writes", "0xc4",
                                   numbers({{selections, reads, writes}}));
        result.fields.emplace_back("mc_vccd_page", "Latched page", "0xc4", std::to_string(page));
        result.fields.emplace_back("mc_vccd_gate", "EC mode", "EC[4,0]", std::to_string(gate));
        result.fields.emplace_back("mc_vccd_page20", "Page 0x20 words", "0x48, 0x4c, 0x50", numbers(pages[0]));
        result.fields.emplace_back("mc_vccd_page2f", "Page 0x2f words", "0x48, 0x4c, 0x50", numbers(pages[1]));
        if (traceRequested) {
            result.fields.emplace_back("mc_vccd_trace", "Ordered transactions", "[" + trace + "]", std::to_string(traceCount));
            result.fields.emplace_back("mc_vccd_words", "EC word transfers", "[" + transfers + "]", std::to_string(reads));
        }
    }
};
}

void decodeR6W790B(const Json &inputs, BoardPanelResult &result, const std::map<std::string, std::string> *overrides) {
    const bool apply = result.action == "mc-vccd-apply";
    check(result.board == "w790" && (apply || result.action == "mc-vccd-refresh"), "Expected W790 MC_VCCD window");
    const auto source = text(inputs.at("source_build"));
    check(source == "linux-1506" || source == "windows-1506", "Unknown W790 MC_VCCD source build");
    bool trace = false;
    if (inputs.has("include_trace")) {
        const Json &option = inputs.at("include_trace");
        check(option.kind == Json::Boolean, "Expected Boolean MC_VCCD trace option");
        trace = option.text == "true";
    }
    Controller controller(inputs, inputs.at("device"), source == "windows-1506", trace);
    std::string edit;
    if (apply) {
        const auto &edits = inputs.at("edits");
        check(edits.kind == Json::Object && edits.members.size() == 1, "Expected only the MC_VCCD editor");
        edit = text(edits.at("lineEdit_5"));
        if (overrides) {
            for (const auto &entry : *overrides) {
                check(entry.first == "lineEdit_5", "Unknown MC_VCCD editor override");
                edit = entry.second;
            }
        }
        result.panelTextEdits.emplace_back("lineEdit_5", "MC_VCCD", edit);
    } else {
        check(!inputs.has("edits") && !overrides, "MC_VCCD refresh has no editable controls");
    }
    result.panel = "w790_mb";
    controller.run(apply, edit);
    controller.publish(result);
}
} }
