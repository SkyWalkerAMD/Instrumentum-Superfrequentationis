// SPDX-License-Identifier: GPL-2.0-only
#include "r6_trx50_b.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"
#include "r5_trx50_a.h"
#include "tr5_loadline.h"
#include <array>
#include <iomanip>
#include <limits>
#include <locale>
#include <set>
#include <sstream>
#include <tuple>
#include <utility>
#include <vector>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;
const std::array<const char *, 8> edits{{
    "lineEdit_8", "lineEdit_9", "lineEdit_10", "lineEdit_11",
    "lineEdit_13", "lineEdit_14", "lineEdit_15", "lineEdit_18"}};

bool probe(const Json &in, const char *name) {
    const auto &value = in.at(name);
    check(value.kind == Json::Boolean, "Expected a fallback controller probe reply");
    return value.text == "true";
}

std::string hexadecimal(unsigned value, int width) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::hex << std::setfill('0') << std::setw(width) << value;
    return out.str();
}

// These are different original objects (vrm1928 and vrm1929). The two temporary
// vrm192c instances use the same conversion as the regular tr5_mb2 window.
unsigned loadlineWord(unsigned address, const std::string &text) {
    constexpr unsigned amd[] = {0xd040, 0xc86d, 0xc860, 0xc84d, 0xc83a, 0xc826, 0xc813, 0xc802};
    constexpr unsigned sixC[] = {0xc8e0, 0xc8bb, 0xc88d, 0xc87e, 0xc85e, 0xc83f, 0xc826, 0xc802};
    const unsigned level = boardQtLoadlineLevel(text);
    if (address == 0x40) return amd[level - 1];
    if (address == 0x6c) return sixC[level - 1];
    return tr5LoadlineWord(text);
}

struct Rail {
    unsigned address, page, reg;
    const char *label;
};
using Device = std::pair<std::string, unsigned>;
using Register = std::tuple<std::string, unsigned, unsigned, unsigned>;
using AmdKey = std::pair<std::string, std::string>;

struct AmdStatus {
    std::vector<unsigned> busy, done;
    std::set<unsigned> refusedLaunches;
};

std::vector<unsigned> statusBytes(const Json &arr) {
    check(arr.kind == Json::Array, "Expected an AMD status-byte capture");
    std::vector<unsigned> bytes;
    for (const auto &item : arr.items) bytes.push_back(uint(item, 255));
    return bytes;
}

std::map<AmdKey, AmdStatus> amdStatus(const Json &raw) {
    check(raw.kind == Json::Object, "Expected AMD status grouped by edit and operation");
    std::map<AmdKey, AmdStatus> result;
    for (const auto &edit : raw.members) {
        check((edit.first == "lineEdit_9" || edit.first == "lineEdit_11") && edit.second.kind == Json::Object,
              "Only the AMD load-line and OCP edits use this status register");
        for (const auto &entry : edit.second.members) {
            check(entry.first == "page" || entry.first == "word", "Unknown AMD fallback VRM operation");
            const auto &data = entry.second;
            AmdStatus status{statusBytes(data.at("busy_raw")), statusBytes(data.at("done_raw")), {}};
            if (data.has("refused_launches")) {
                const auto &list = data.at("refused_launches");
                check(list.kind == Json::Array, "Expected AMD launch refusal indices");
                for (const auto &i : list.items)
                    check(status.refusedLaunches.insert(uint(i, std::numeric_limits<unsigned>::max())).second,
                          "Duplicate AMD launch refusal");
            }
            check(data.members.size() == (data.has("refused_launches") ? 3u : 2u), "Unknown AMD status field");
            result.emplace(AmdKey{edit.first, entry.first}, std::move(status));
        }
    }
    return result;
}

Device captureDevice(const Json &item) {
    const auto &bus = item.at("bus");
    const unsigned a = uint(item.at("address"), 255);
    check(bus.kind == Json::String && ((bus.text == "amd-smb" && a == 0x40) ||
          (bus.text == "ec-smb" && (a == 0x80 || a == 0x84 || a == 0x88 || a == 0x90 || a == 0xa0 || a == 0x6c))),
          "Unknown fallback transport or device");
    return Device{bus.text, a};
}

class Click {
    BoardPanelResult &result;
    const Json &modes;
    const unsigned initialPage;
    unsigned mode;
    unsigned wait = std::numeric_limits<unsigned>::max();
    unsigned count = 0;
    bool pending = false;
    std::set<unsigned> refused;
    std::map<Device, unsigned> pages;
    std::map<Register, unsigned> words;
    std::map<AmdKey, AmdStatus> amdStatuses;
    std::string gates;

    void applyTransfer(const Device &device, const std::string &op, unsigned reg, unsigned value, unsigned &page) {
        if (op == "page") pages[device] = page = value;
        else if (op == "word") words[Register{device.first, device.second, page, reg}] = value;
        else if (op == "mode") mode = value;
    }

    bool pollAmd(const AmdStatus &status, const std::string &source, const Device &device, const std::string &op,
                 unsigned reg, unsigned value, const std::string &port, unsigned &page, bool &accepted) {
        const std::string prefix = "amd_" + source + "_" + op + "_";
        const std::string label = source + " " + device.first + " " + op;
        std::size_t busyReads = 0, doneReads = 0;
        unsigned busyDelays = 0, doneDelays = 0, launches = 0;
        auto finish = [&](const std::string &state, bool completed) {
            auto field = [&](const char *id, std::size_t qty) {
                const auto s = std::to_string(qty);
                result.fields.emplace_back(prefix + id, label + " " + id, s, s);
            };
            field("busy_reads", busyReads);
            field("done_reads", doneReads);
            field("busy_delays", busyDelays);
            field("done_delays", doneDelays);
            field("launches", launches);
            result.fields.emplace_back(prefix + "state", label + " completion", state, state);
            if (!completed) {
                pending = true;
                result.fields.emplace_back("wait", label, port, "Waiting");
            }
            return completed;
        };
        // legacy_quirk tr5_fallback_amd_status_recheck_reissues_transfer:
        // the ordinary 0x232c70/0x232ad0 helpers retain both delay counters
        // across a new launch after a failed second status read.
        for (;;) {
            for (;;) {
                if (busyReads == status.busy.size()) return finish("pending-busy", false);
                const unsigned raw = status.busy[busyReads++];
                if (!(raw & 1u) || busyDelays == 20) break;
                ++busyDelays;
            }
            const bool applied = refused.count(count) == 0 && status.refusedLaunches.count(launches) == 0;
            if (applied) {
                applyTransfer(device, op, reg, value, page);
                accepted = true;
            }
            result.fields.emplace_back(prefix + "launch_" + std::to_string(launches), label,
                                       port + " 0x" + hexadecimal(value, 4),
                                       std::string(applied ? "Accepted, page " : "Rejected, page ") + std::to_string(page));
            ++launches;
            for (;;) {
                if (doneReads == status.done.size()) return finish("pending-done", false);
                if (((status.done[doneReads++] >> 1) & 15u) == 1u) break;
                if (++doneDelays == 20) break;
            }
            if (doneReads == status.done.size()) return finish("pending-recheck", false);
            if (((status.done[doneReads++] >> 1) & 15u) == 1u) return finish("ready", true);
            if (doneDelays == 20) return finish("timeout", true);
        }
    }

    bool transfer(const std::string &source, const std::string &bus, const std::string &op,
                  unsigned address, unsigned reg, unsigned value) {
        const Device device{bus, address};
        const auto previous = pages.find(device);
        unsigned page = previous == pages.end() ? initialPage : previous->second;
        const std::string port = "0x" + hexadecimal(address, 2) + " 0x" + hexadecimal(reg, 2);
        const std::string label = source + " " + bus + " " + op;
        const std::string pageKey = std::to_string(page);
        if (count == wait || (op == "read" && !modes.has(pageKey.c_str()))) {
            result.fields.emplace_back("wait", label, port, "Waiting");
            pending = true;
            return false;
        }
        bool accepted = refused.count(count) == 0;
        if (op == "read") value = uint(modes.at(pageKey.c_str()), 255);
        const auto capture = amdStatuses.find(AmdKey{source, op});
        if (bus == "amd-smb" && capture != amdStatuses.end()) {
            accepted = false;
            if (!pollAmd(capture->second, source, device, op, reg, value, port, page, accepted)) return false;
        } else if (accepted) applyTransfer(device, op, reg, value, page);
        std::string display = accepted ? "Accepted" : "Rejected";
        if (op != "mode") display += ", page " + std::to_string(page);
        result.fields.emplace_back("transfer_" + std::to_string(count++), label,
                                   port + " 0x" + hexadecimal(value, 4), display);
        return true;
    }

public:
    Click(const Json &in, BoardPanelResult &out)
        : result(out), modes(in.at("vout_modes")), initialPage(uint(in.at("initial_page"), 255)),
          mode(uint(in.at("initial_ec_mode"), 255)) {
        check(modes.kind == Json::Object, "Expected captured VOUT_MODE replies by selected 0x80 page");
        for (const auto &item : modes.members) {
            const auto &key = item.first;
            check(!key.empty() && key.size() <= 3 && key.find_first_not_of("0123456789") == std::string::npos &&
                  (key.size() == 1 || key.front() != '0') && (key.size() < 3 || key <= "255"), "Invalid VOUT_MODE page key");
            (void)uint(item.second, 255);
        }
        if (in.has("amd_status")) {
            check(probe(in, "probe_6c"), "AMD status requires the ordinary 0x6c-present fallback route");
            amdStatuses = amdStatus(in.at("amd_status"));
        }
        if (in.has("wait_before")) wait = uint(in.at("wait_before"), 35);
        if (in.has("refused")) {
            const auto &list = in.at("refused");
            check(list.kind == Json::Array, "Expected indices of refused fallback writes");
            for (const auto &item : list.items) {
                const unsigned index = uint(item, 35);
                check(index != 1 && index != 3 && refused.insert(index).second,
                      "Read or duplicate index in fallback write refusals");
            }
        }
        if (in.has("initial_pages")) {
            const auto &list = in.at("initial_pages");
            check(list.kind == Json::Array, "Expected selected fallback device pages");
            for (const auto &item : list.items)
                check(pages.emplace(captureDevice(item), uint(item.at("page"), 255)).second,
                      "Duplicate initial fallback device page");
        }
        if (in.has("initial_words")) {
            const auto &list = in.at("initial_words");
            check(list.kind == Json::Array, "Expected initial fallback register words");
            for (const auto &item : list.items) {
                const auto device = captureDevice(item);
                const unsigned reg = uint(item.at("command"), 255);
                check(reg == 0x28 || reg == 0x46, "Invalid fallback register");
                const Register key{device.first, device.second, uint(item.at("page"), 255), reg};
                check(words.emplace(key, uint(item.at("word"), 65535)).second, "Duplicate fallback register");
            }
        }
    }

    bool localController(const char *name) {
        return transfer(name, "ec-smb", "page", 0x80, 0, 0) &&
               transfer(name, "ec-smb", "read", 0x80, 0x20, 0);
    }

    bool edit(std::size_t field, std::size_t valueFrom, const Rail &rail,
              const std::array<std::string, 8> &texts) {
        if (!gates.empty()) gates += " ";
        gates += edits[field];
        if (texts[field].empty()) return true;
        const auto &text = texts[valueFrom];
        const unsigned numeric = static_cast<unsigned>(boardQtEditNumber(text, false));
        result.fields.emplace_back("value_" + std::string(edits[field]), rail.label, edits[valueFrom],
                                   std::to_string(numeric));
        const bool amd = rail.address == 0x40;
        // legacy_quirk tr5_fallback_amd_ocp_overflow_writes_zero: CVTTSD2SI
        // converts an unsigned value >= 2^31 to INT_MIN before the word write.
        const unsigned word = rail.reg == 0x28 ? loadlineWord(rail.address, text) :
                              (amd && numeric >= 0x80000000u ? 0u : numeric & 0xffffu);
        const char *bus = amd ? "amd-smb" : "ec-smb";
        const char *source = edits[field];
        if (!amd && !transfer(source, "ec-ram", "mode", 4, 0, 0)) return false;
        if (!transfer(source, bus, "page", rail.address, 0, rail.page) ||
            !transfer(source, bus, "word", rail.address, rail.reg, word)) return false;
        // legacy_quirk tr5_loadline_restore_forces_ec_mode_two
        return amd || transfer(source, "ec-ram", "mode", 4, 0, 2);
    }

    void finish() {
        if (!pending) result.fields.emplace_back("messageBox", "Write", "", "Applied!");
        result.fields.emplace_back("refresh_dispatch", "tr5_mb::refresh", pending ? "0" : "1",
                                   pending ? "Not reached" : "Called");
        result.fields.emplace_back("gate_order", "Edit gates reached", gates, gates);
        result.fields.emplace_back("ec_mode", "EC bank 4 register 0", "0x" + hexadecimal(mode, 2),
                                   std::to_string(mode));
        for (const auto &item : words) {
            const auto &key = item.first;
            const auto name = std::get<0>(key) + "_" + hexadecimal(std::get<1>(key), 2) +
                              "_" + std::to_string(std::get<2>(key)) + "_" + hexadecimal(std::get<3>(key), 2);
            result.fields.emplace_back("word_" + name, "Stored " + name, "0x" + hexadecimal(item.second, 4),
                                       std::to_string(item.second));
        }
        result.detail = pending ? "Waiting for a captured fallback VRM transfer" :
                                  "Fallback VRM Apply returned and called refresh";
    }
};
}

void decodeR6Trx50B(const Json &in, BoardPanelResult &result,
                    const std::map<std::string, std::string> *overrides) {
    const auto &build = in.at("source");
    check(result.action == "fallback-vrm-apply" && build.kind == Json::String && build.text == "linux",
          "Expected the Linux tr5_mb second Apply capture");
    checkTr5FallbackRoute(in, result, false);
    result.panel = "tr5_mb";
    const bool sixC = probe(in, "probe_6c");
    const unsigned supplyA = probe(in, "probe_88") ? 0x88u : 0x84u;
    const unsigned supplyB = probe(in, "probe_a0") ? 0xa0u : 0x90u;
    // legacy_quirk tr5_fallback_loadline_uses_fixed_88_a0: the two local
    // vrm192c objects receive fixed addresses even when the OCP probes fall back.
    const std::array<Rail, 8> rails{{
        {0x88, 0, 0x28, "First load-line"}, {sixC ? 0x40u : 0x88u, 1, 0x28, "Second load-line"},
        {supplyA, 0, 0x46, "First OCP"}, {sixC ? 0x40u : supplyA, 1, 0x46, "Second OCP"},
        {0xa0, 0, 0x28, "Third load-line"}, {supplyB, 0, 0x46, "Third OCP"},
        {sixC ? 0x6cu : 0xa0u, sixC ? 0u : 1u, 0x28, "Fourth load-line"},
        {sixC ? 0x6cu : supplyB, sixC ? 0u : 1u, 0x46, "Fourth OCP"}}};
    const Json &saved = in.at("edits");
    check(saved.kind == Json::Object && saved.members.size() == edits.size(), "Expected eight TR5 VRM edits");
    std::array<std::string, 8> texts;
    for (std::size_t i = 0; i < edits.size(); ++i) {
        const Json &value = saved.at(edits[i]);
        check(value.kind == Json::String, "Expected TR5 VRM edit text");
        texts[i] = value.text;
        if (overrides && overrides->count(edits[i])) texts[i] = overrides->at(edits[i]);
        result.panelTextEdits.emplace_back(edits[i], rails[i].label, texts[i]);
    }
    if (overrides) for (const auto &item : *overrides)
        check(saved.has(item.first.c_str()), "Unknown TR5 fallback VRM edit");
    Click click(in, result);
    if (click.localController("local88") && click.localController("locala0")) {
        for (std::size_t i = 0; i < rails.size(); ++i) {
            // legacy_quirk tr5_fallback_ll2_reads_other_edit: the absent-6c
            // branch checks lineEdit_15, then reads the text of lineEdit_13.
            const std::size_t source = i == 6 && !sixC ? 4 : i;
            if (!click.edit(i, source, rails[i], texts)) break;
        }
    }
    click.finish();
}
} }
