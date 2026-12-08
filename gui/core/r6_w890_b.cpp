// SPDX-License-Identifier: GPL-2.0-only
#include "r6_w890_b.h"
#include "board_panel.h"
#include "bounded_json.h"
#include "r5_w890_a.h"

#include <algorithm>
#include <array>
#include <set>
#include <tuple>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
using Edits = std::map<std::string, std::string>;
using Registers = std::map<std::tuple<unsigned, unsigned, std::size_t>, unsigned>;

struct Rail {
    const char *name, *button;
    unsigned writeAddress, readAddress, page, firstEdit, firstCombo;
};
// legacy_quirk w890_faon_ehv_apply_alias_base_page_zero: the independently
// constructed A4/A8 reader objects share the 0x80 page-zero writer address.
constexpr Rail rails[] = {
    {"vcore", "pushButton",   0xa0, 0xa0, 0, 1, 1},
    {"faon",  "pushButton_4", 0x80, 0xa4, 0, 10, 13},
    {"ehv",   "pushButton_3", 0x80, 0xa8, 0, 7, 9},
    {"fivra", "pushButton_2", 0x80, 0xa4, 1, 4, 5}
};
constexpr std::array<const char *, 6> fields{{"vmin", "vmax", "loadline", "iout", "temp", "dvid"}};
constexpr std::array<unsigned, 6> commands{{0x2b, 0x24, 7, 1, 2, 5}};
constexpr std::array<const char *, 7> labels{{"VMin", "VMax", "Gamer LL", "IOut scale",
                                               "Temperature scale", "DVID up", "DVID down"}};

void field(BoardPanelResult &r, const std::string &key, const std::string &label, const std::string &value) {
    r.fields.emplace_back(key, label, value, value);
}

std::string widget(const char *name, unsigned id) {
    return id == 1 ? name : std::string(name) + "_" + std::to_string(id);
}

int combo(const std::string &value, int maximum) {
    for (int i = -1; i <= maximum; ++i)
        if (std::to_string(i) == value) return i;
    throw std::invalid_argument("W890 VRM combo is outside its original item range");
}

struct Form {
    std::array<std::string, 3> edits;
    std::array<int, 4> combos{};
    Edits visible;
};

Form readForm(const Json &inputs, const Rail &rail, const Edits *overrides, BoardPanelResult &r) {
    const auto &edits = inputs.at("edits");
    const auto &combos = inputs.at("combos");
    check(edits.kind == Json::Object && edits.members.size() == 3 &&
          combos.kind == Json::Object && combos.members.size() == 4, "Expected seven controls of the selected rail");
    Form form;
    for (unsigned i = 0; i < 7; ++i) {
        const bool text = i < 3;
        const auto key = text ? widget("lineEdit", rail.firstEdit + i) : widget("comboBox", rail.firstCombo + i - 3);
        const auto &source = (text ? edits : combos).at(key.c_str());
        check(source.kind == (text ? Json::String : Json::Number), "Invalid W890 edit or combo type");
        const int maximum = text ? -1 : W890McMaximumIndices[i - 3];
        if (!text) combo(source.text, maximum);
        const auto value = overrides && overrides->count(key) ? overrides->at(key) : source.text;
        if (text) form.edits[i] = value;
        else form.combos[i - 3] = combo(value, maximum);
        form.visible[key] = value;
        r.panelTextEdits.emplace_back(key, labels[i], value, maximum);
    }
    if (overrides) for (const auto &item : *overrides)
        check(form.visible.count(item.first) != 0, "W890 VRM edit belongs to another button or window");
    return form;
}

Registers readRegisters(const Json &rows) {
    check(rows.kind == Json::Array && rows.items.size() <= 24, "Invalid initial W890 register count");
    Registers regs;
    for (const auto &row : rows.items) {
        check(row.kind == Json::Array && row.items.size() == 4, "Expected address, page, setting, word");
        const unsigned address = uint(row.items[0], 255);
        check(address == 0x80 || address == 0xa0, "Unknown independent VRM writer address");
        const auto &name = row.items[2];
        const auto it = std::find(fields.begin(), fields.end(), name.text);
        check(name.kind == Json::String && it != fields.end(), "Unknown W890 base register");
        const auto key = std::make_tuple(address, uint(row.items[1], 1), static_cast<std::size_t>(it - fields.begin()));
        check(regs.emplace(key, uint(row.items[3], 65535)).second, "Duplicate W890 initial register");
    }
    return regs;
}

struct Writer {
    Registers registers;
    unsigned page, gate, count = 0;
    std::set<unsigned> refusals;
    std::string trace;
    explicit Writer(const Json &inputs)
        : registers(readRegisters(inputs.at("initial_registers"))),
          page(uint(inputs.at("initial_write_page"), 1)), gate(uint(inputs.at("initial_gate"), 255)) {
        const auto &items = inputs.at("refused_transfers");
        check(items.kind == Json::Array, "Expected refused transfer indices");
        for (const auto &n : items.items)
            check(refusals.insert(uint(n, 27)).second, "Duplicate refused W890 transfer");
    }

    bool record(const char *op, unsigned addr, unsigned cmd, const std::string &value) {
        const bool ok = refusals.count(count++) == 0;
        if (!trace.empty()) trace += ";";
        trace += std::string(op) + "," + std::to_string(addr) + "," + std::to_string(cmd) + "," +
                 value + (ok ? ",1" : ",0");
        return ok;
    }

    void write(const Rail &rail, std::size_t i, unsigned value, BoardPanelResult &r) {
        if (record("gate", 4, 0, "0")) gate = 0;
        if (record("page", rail.writeAddress, 0, std::to_string(rail.page))) page = rail.page;
        const bool block = i >= 2;
        const std::string payload = block ? ("1:" + std::to_string(commands[i]) + ":" +
            std::to_string(value & 255u) + ":" + std::to_string(value >> 8)) : std::to_string(value);
        if (record(block ? "block" : "word", rail.writeAddress, block ? 0xcdu : commands[i], payload))
            registers[std::make_tuple(rail.writeAddress, page, i)] = value;
        if (block) record("block", rail.writeAddress, 0xcd, "0:0:0:0");
        if (record("gate", 4, 0, "2")) gate = 2;
        field(r, std::string("rail_write_") + fields[i], std::string("Requested ") + fields[i], std::to_string(value));
    }

    std::string state() const {
        std::string out;
        for (const auto &entry : registers) {
            if (!out.empty()) out += ";";
            out += std::to_string(std::get<0>(entry.first)) + "," + std::to_string(std::get<1>(entry.first)) +
                   "," + fields[std::get<2>(entry.first)] + "," + std::to_string(entry.second);
        }
        return out;
    }
};

Json mode(unsigned byte) {
    Json out;
    out.kind = Json::Number;
    out.text = std::to_string(static_cast<int>(byte & 31u) - 32);
    return out;
}

std::array<unsigned, 4> constructorModes(const Json &inputs) {
    const bool separate = inputs.has("constructor_modes_at_80");
    check(separate != inputs.has("mode_reply_at_80"), "Provide four ordered constructor replies or one common reply");
    std::array<unsigned, 4> replies;
    if (separate) {
        const auto &source = inputs.at("constructor_modes_at_80");
        check(source.kind == Json::Array && source.items.size() == replies.size(),
              "Expected VCore, FAON/FIVRA, EHV and MC constructor replies");
        for (std::size_t i = 0; i < replies.size(); ++i) replies[i] = uint(source.items[i], 255);
    } else replies.fill(uint(inputs.at("mode_reply_at_80"), 255));
    return replies;
}

void checkGate(const Json &event, unsigned value) {
    check(event.kind == Json::Object && event.members.size() == 4 &&
          capture_json::equals(event.at("op"), Json::String, "write-ecram") &&
          uint(event.at("bank"), 255) == 0 && uint(event.at("index"), 255) == 4 &&
          uint(event.at("value"), 255) == value, "Unexpected A0 VRM EC gate");
}

std::string refresh(const Json &input, const Json &vcoreExponent, BoardPanelResult &r,
                    unsigned &gate, std::size_t &published) {
    const auto &events = input.at("refresh_trace");
    const auto &modes = input.at("refresh_modes");
    check(events.kind == Json::Array && events.items.size() <= 76, "Expected a prefix of the 76 W890 EC transfers");
    check(modes.kind == Json::Array && modes.items.size() == 5, "Expected A4 p0/p1, A8 p0 and AC p0/p1 VOUT_MODE");
    std::array<Json, 5> exponents;
    for (std::size_t i = 0; i < exponents.size(); ++i) exponents[i] = mode(uint(modes.items[i], 255));
    constexpr std::array<std::size_t, 4> lengths{{14, 24, 14, 24}};
    static const char *const actions[] = {"vrm-refresh", "vrm-dual-refresh", "vrm-ehv-refresh", "vrm-mc-refresh"};
    auto first = events.items.begin();
    for (std::size_t group = 0; group < lengths.size(); ++group) {
        const auto available = static_cast<std::size_t>(events.items.end() - first);
        const auto n = std::min(available, lengths[group]);
        if (!n) return "capture-ended";
        const auto last = first + static_cast<std::ptrdiff_t>(n);
        Json capture;
        capture.kind = Json::Object;
        auto &ec = capture.members["ec_trace"];
        ec.kind = Json::Object;
        if (group == 0 || group == 2) {
            ec.members["controller_exponent"] = group == 0 ? vcoreExponent : exponents[2];
        } else {
            auto &pages = ec.members["controller_exponents"];
            pages.kind = Json::Array;
            const std::size_t index = group == 1 ? 0 : 3;
            pages.items = {exponents[index], exponents[index + 1]};
        }
        auto &transactions = ec.members["transactions"];
        transactions.kind = Json::Array;
        const bool complete = n == lengths[group];
        if (group == 0) {
            // The older VCore capture starts just after its gate helper and
            // ends just before restore. The complete Apply invokes both.
            checkGate(*first, 0);
            transactions.items.assign(first + 1, complete ? last - 1 : last);
        } else transactions.items.assign(first, last);
        BoardPanelResult values;
        try {
            decodeW890BoardAction(actions[group], capture, values);
        } catch (const std::invalid_argument &error) {
            const std::string why = error.what();
            if (why == "VRM EC read-block is missing index 3") {
                // A vector exception stops the whole window before its EC
                // restore. Earlier groups have already called their setters.
                checkW890ShortVrmTrace(capture);
                check(last == events.items.end() && !complete, "Unexpected transfers after W890 range error");
                gate = 0;
                return "vector-range-error";
            }
            if (!complete && (why == "Missing VRM EC transaction" || why == "Missing VRM EC RAM gate")) {
                gate = 0;
                return "capture-ended";
            }
            throw;
        }
        if (!complete) {
            gate = 0;
            return "capture-ended";
        }
        if (group == 0) checkGate(*(last - 1), 2);
        gate = 2;
        published += values.fields.size();
        r.fields.insert(r.fields.end(), values.fields.begin(), values.fields.end());
        first = last;
    }
    return "refreshed";
}

void retain(const Json &input, const Edits &edits, BoardPanelResult &r) {
    Edits visible;
    if (input.has("prior_controls")) {
        const auto &before = input.at("prior_controls");
        check(before.kind == Json::Object && before.members.size() <= 42, "Invalid prior W890 controls");
        for (const auto &item : before.members) {
            bool valid = false;
            for (unsigned id = 1; id <= 18 && !valid; ++id) valid = widget("lineEdit", id) == item.first;
            for (unsigned id = 1; id <= 24 && !valid; ++id) valid = widget("comboBox", id) == item.first;
            check(valid && item.second.kind == Json::String, "Unknown prior W890 control");
            visible[item.first] = item.second.text;
        }
    }
    for (const auto &item : edits) visible[item.first] = item.second;
    for (const auto &row : r.fields) visible.erase(row.control);
    for (const auto &item : visible) field(r, item.first, "Retained control", item.second);
}
}

std::string refreshW890RailWindow(const Json &inputs, unsigned vcoreMode, BoardPanelResult &r,
                                  unsigned &gate, std::size_t &published, const Edits &edits) {
    const auto outcome = refresh(inputs, mode(vcoreMode), r, gate, published);
    retain(inputs, edits, r);
    return outcome;
}

void decodeR6W890B(const Json &inputs, BoardPanelResult &r, const Edits *overrides) {
    check(inputs.kind == Json::Object && inputs.members.size() == (inputs.has("prior_controls") ? 11u : 10u),
          "Unexpected W890 independent rail inputs");
    const auto &name = inputs.at("rail");
    const auto rail = std::find_if(std::begin(rails), std::end(rails),
        [&](const Rail &entry) { return capture_json::equals(name, Json::String, entry.name); });
    check(rail != std::end(rails), "Unknown W890 independent VRM rail");
    r.panel = "w890_vrm_module";
    const auto form = readForm(inputs, *rail, overrides, r);
    Writer w(inputs);
    // legacy_quirk w890_vcore_apply_uses_mode_probed_at_0x80: the base
    // constructor probes 0x80 before VCore's address becomes 0xa0. Its
    // exponent drives both VCore setters and its subsequent measurement.
    const auto replies = constructorModes(inputs);
    const std::size_t constructor = rail->readAddress == 0xa0 ? 0u : rail->readAddress == 0xa4 ? 1u : 2u;
    const int exponent = static_cast<int>(replies[constructor] & 31u) - 32;
    field(r, "rail_write_address", "Base writer address", std::to_string(rail->writeAddress));
    field(r, "rail_read_address", "Refresh address", std::to_string(rail->readAddress));
    field(r, "rail_base_exponent", "VOUT_MODE exponent from 0x80", std::to_string(exponent));
    field(r, "rail_constructor_modes", "0x80 replies for VCore, FAON/FIVRA, EHV and MC",
          std::to_string(replies[0]) + "," + std::to_string(replies[1]) + "," +
          std::to_string(replies[2]) + "," + std::to_string(replies[3]));
    field(r, "rail_vcore_read_exponent", "VCore refresh exponent", mode(replies[0]).text);
    for (std::size_t i = 0; i < form.edits.size(); ++i) {
        if (!form.edits[i].empty())
            w.write(*rail, i, i == 2 ? w890GamerLoadlineWord(form.edits[i]) :
                    w890BaseVoltageWord(form.edits[i], exponent), r);
    }
    const auto combos = w890GamerComboWords(form.combos);
    for (std::size_t i = 0; i < combos.size(); ++i) w.write(*rail, i + 3, combos[i], r);
    check(w.refusals.empty() || *w.refusals.rbegin() < w.count, "Refusal beyond the last W890 writer transfer");
    field(r, "rail_apply_transfers", "Attempted write transfers", std::to_string(w.count));
    r.fields.emplace_back("rail_apply_trace", "Write transfers in original order", w.trace,
                          std::to_string(w.count) + " transfers");
    field(r, "rail_final_page", "Writer page after Apply", std::to_string(w.page));
    field(r, "rail_gate_after_apply", "EC gate after Apply", std::to_string(w.gate));
    field(r, "rail_registers", "Simulated written registers", w.state());
    r.fields.emplace_back(rail->button, "Write", "", "Applied!");
    std::size_t published = 0;
    const auto outcome = refreshW890RailWindow(inputs, replies[0], r, w.gate, published, form.visible);
    field(r, "rail_refresh_transfers", "Observed refresh transfers", std::to_string(inputs.at("refresh_trace").items.size()));
    field(r, "rail_published", "Refresh setters reached", std::to_string(published));
    field(r, "rail_gate_after_refresh", "EC gate at end of captured refresh", std::to_string(w.gate));
    field(r, "rail_outcome", "Refresh result", outcome);
    r.detail = std::string(rail->name) + " Apply issued its notice. Refresh published " +
               std::to_string(published) + " of 42 controls.";
}
} }
