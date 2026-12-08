// SPDX-License-Identifier: GPL-2.0-only
#include "r6_trx50_a.h"
#include "board_panel.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include "r5_trx50_a.h"
#include "tr5_loadline.h"
#include <algorithm>
#include <array>
#include <set>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using capture_json::uint;

std::string text(const Json &value) {
    check(value.kind == Json::String, "Expected TR5 captured text");
    return value.text;
}

bool flag(const Json &value) {
    check(value.kind == Json::Boolean, "Expected TR5 probe or checkbox Boolean");
    return value.text == "true";
}

std::string deviceKey(unsigned address) {
    const char digits[] = "0123456789abcdef";
    return std::string(1, digits[address >> 4]) + digits[address & 15];
}

unsigned addressFromKey(const std::string &key) {
    check(key.size() == 2 && capture_json::hexDigit(key[0]) < 16 && capture_json::hexDigit(key[1]) < 16,
          "Expected a two-digit simulated TR5 device address");
    const unsigned address = capture_json::hexDigit(key[0]) * 16u + capture_json::hexDigit(key[1]);
    check(deviceKey(address) == key, "Use lowercase hexadecimal TR5 device keys");
    return address;
}

std::string oldValue(const Json &in, const char *control) {
    if (!in.has("prior_display")) return "Previous value not captured";
    const Json &old = in.at("prior_display");
    check(old.kind == Json::Object, "Expected prior TR5 controls");
    return old.has(control) ? text(old.at(control)) : "Previous value not captured";
}

enum class Operation { Select, ReadWord, WriteWord, BlockWrite, BlockRead };

struct Device {
    unsigned page = 0;
    std::array<std::uint16_t, 2> words{{0, 0}};
    bool hasWords = false;
};

class PagedBus {
    BoardPanelResult &out;
    std::map<unsigned, Device> devices;
    std::map<std::string, std::vector<unsigned>> busy, refuse;
    std::map<std::string, unsigned> serials;
    std::string wait;
    unsigned frameCount = 0, eventCount = 0;
    static void parseSchedule(const Json &source, const std::set<std::string> &allowed,
                              std::map<std::string, std::vector<unsigned>> &out, bool refusals) {
        check(source.kind == Json::Object, "Expected TR5 per-command device replies");
        for (const auto &item : source.members) {
            check(allowed.count(item.first) != 0 && item.second.kind == Json::Array && item.second.items.size() <= 128,
                  "Unknown TR5 transfer or invalid reply list");
            auto &list = out[item.first];
            for (const Json &reply : item.second.items) {
                const unsigned value = uint(reply, 65535);
                check(!refusals || value > 0, "Refused TR5 issue numbers start at one");
                list.push_back(value);
            }
        }
    }

public:
    std::string outcome = "returned";
    unsigned ecMode;
    PagedBus(const Json &in, BoardPanelResult &result, const std::set<std::string> &operations,
             const std::set<std::string> &waits)
        : out(result), ecMode(uint(in.at("initial_ec_mode"), 255)) {
        const auto &pages = in.at("initial_pages"), &words = in.at("words");
        check(pages.kind == Json::Object && words.kind == Json::Object, "Expected per-device TR5 pages and words");
        for (const auto &entry : pages.members)
            devices[addressFromKey(entry.first)].page = uint(entry.second, 1);
        for (const auto &entry : words.members) {
            auto &device = devices[addressFromKey(entry.first)];
            check(entry.second.kind == Json::Array && entry.second.items.size() == 2, "Expected two TR5 0x28 words");
            for (unsigned i = 0; i < 2; ++i) device.words[i] = static_cast<std::uint16_t>(uint(entry.second.items[i], 65535));
            device.hasWords = true;
        }
        if (in.has("busy")) parseSchedule(in.at("busy"), operations, busy, false);
        if (in.has("refuse")) parseSchedule(in.at("refuse"), operations, refuse, true);
        if (in.has("wait")) {
            wait = text(in.at("wait"));
            check(waits.count(wait) != 0, "Unknown TR5 wait position");
        }
    }

    bool reached(const std::string &point) {
        if (wait != point) return true;
        outcome = "waiting " + point;
        return false;
    }

    void event(const std::string &phase, const char *kind, unsigned value) {
        out.fields.emplace_back("power_event_" + std::to_string(eventCount++), phase, kind, std::to_string(value));
    }

    void gate(const std::string &phase, unsigned value) {
        ecMode = value;
        event(phase, "ec-mode", value);
    }

    const Device &target(unsigned address) const {
        const auto found = devices.find(address);
        check(found != devices.end() && found->second.hasWords, "Missing TR5 device words for selected address");
        return found->second;
    }

    bool issue(const std::string &key, unsigned address, Operation op, unsigned value = 0,
               const std::string &payload = {}) {
        Device &device = devices[address];
        if (op == Operation::WriteWord || op == Operation::ReadWord) (void)target(address);
        bool again;
        do {
            const unsigned serial = ++serials[key];
            const auto &refused = refuse[key];
            const bool accepted = std::find(refused.begin(), refused.end(), serial) == refused.end();
            const auto before = device.page;
            std::string detail;
            if (op == Operation::Select) {
                if (accepted) device.page = value;
                detail = " requested=" + std::to_string(value);
            } else if (op == Operation::WriteWord || op == Operation::ReadWord) {
                if (op == Operation::WriteWord && accepted)
                    device.words[before] = static_cast<std::uint16_t>(value);
                const unsigned word = op == Operation::ReadWord ? device.words[before] : value;
                detail = " word=" + std::to_string(word);
            } else if (op == Operation::BlockWrite) {
                detail = " payload=" + payload;
            }
            if (op == Operation::Select || op == Operation::WriteWord)
                detail += accepted ? " accepted=true" : " accepted=false";
            const auto &schedule = busy[key];
            const unsigned busyReads = serial <= schedule.size() ? schedule[serial - 1] : 0;
            const bool gotStatus = reached(key + "/status");
            const unsigned polls = gotStatus ? std::min(52u, busyReads + 1u) : 0u;
            out.fields.emplace_back("power_frame_" + std::to_string(frameCount++), key,
                "address=0x" + deviceKey(address) + " page=" + std::to_string(before) + " issue=" + std::to_string(serial),
                "polls=" + std::to_string(polls) + detail);
            if (!gotStatus) return false;
            // The byte/word helpers resend on the 51st response becoming ready.
            again = busyReads == 50;
        } while (again);
        return true;
    }
};

std::set<std::string> commandNames(bool mb2) {
    std::set<std::string> names;
    if (mb2) {
        for (const std::string phase : {"w0", "w1", "r0", "r1"})
            for (const std::string op : {"page", "word"}) names.insert(phase + "/" + op);
    } else {
        for (const std::string phase : {"vcore", "offset"})
            for (const std::string op : {"select", "request", "reply"}) names.insert(phase + "/" + op);
        for (const std::string phase : {"ll88p0", "ll88p1", "lla0p0"})
            for (const std::string op : {"select", "word"}) names.insert(phase + "/" + op);
    }
    return names;
}

std::set<std::string> waitNames(const std::set<std::string> &ops, bool mb2) {
    std::set<std::string> result;
    for (const auto &op : ops) result.insert(op + "/status");
    if (mb2) {
        for (const std::string phase : {"r0", "r1"}) result.insert(phase + "/word/high");
    } else {
        for (const std::string phase : {"vcore", "offset"})
            for (unsigned i = 0; i < 4; ++i) result.insert(phase + "/reply/" + std::to_string(i));
        for (const std::string phase : {"ll88p0", "ll88p1", "lla0p0"})
            for (unsigned i = 0; i < 2; ++i) result.insert(phase + "/word/" + std::to_string(i));
    }
    return result;
}

std::vector<unsigned> replyBytes(const Json &value) {
    const auto str = text(value);
    check(str.size() % 2 == 0 && str.size() <= 512, "Invalid TR5 byte-vector length");
    std::vector<unsigned> bytes;
    for (std::size_t i = 0; i < str.size(); i += 2) {
        const auto a = capture_json::hexDigit(str[i]), b = capture_json::hexDigit(str[i + 1]);
        check(a < 16 && b < 16, "Invalid TR5 hexadecimal reply");
        bytes.push_back(a * 16u + b);
    }
    return bytes;
}

bool powerBlock(PagedBus &bus, const Json &in, unsigned address, const std::string &phase, unsigned &raw) {
    bus.gate(phase, 0);
    if (!bus.issue(phase + "/select", address, Operation::Select) ||
        !bus.issue(phase + "/request", address, Operation::BlockWrite, 0, phase == "vcore" ? "00000020" : "00000030"))
        return false;
    const auto bytes = replyBytes(in.at("reply").at(phase.c_str()));
    if (in.has("abi_length") && in.at("abi_length").has(phase.c_str())) {
        const unsigned length = uint(in.at("abi_length").at(phase.c_str()), 255);
        bus.event(phase, "injected-vector-length", length);
        if (length < 4) {
            bus.outcome = "out_of_range " + phase;
            return false;
        }
        check(bytes.size() >= 4, "A four-byte returned vector needs all its consumed bytes");
    } else {
        if (!bus.issue(phase + "/reply", address, Operation::BlockRead)) return false;
        for (unsigned i = 0; i < 4; ++i) {
            const auto at = phase + "/reply/" + std::to_string(i);
            if (!bus.reached(at)) return false;
            if (i >= bytes.size()) {
                bus.outcome = "waiting " + at;
                return false;
            }
        }
    }
    raw = phase == "vcore" ? ((bytes[3] << 8) | bytes[2]) & 0xfffu : bytes[2];
    if (!bus.issue(phase + "/request", address, Operation::BlockWrite, 0, "00000000")) return false;
    bus.gate(phase, 2);
    return true;
}

bool fallbackWord(PagedBus &bus, const std::string &phase, unsigned address, unsigned page, unsigned &level) {
    bus.gate(phase, 0);
    if (!bus.issue(phase + "/select", address, Operation::Select, page) ||
        !bus.issue(phase + "/word", address, Operation::ReadWord) ||
        !bus.reached(phase + "/word/0") || !bus.reached(phase + "/word/1")) return false;
    const auto &device = bus.target(address);
    level = tr5LoadlineLevel(device.words[device.page]);
    bus.gate(phase, 2);
    return true;
}

void fallback(const Json &in, BoardPanelResult &out, PagedBus &bus) {
    out.panel = "tr5_mb";
    checkTr5FallbackRoute(in, out, false);
    const bool sixC = flag(in.at("probe_6c"));
    const unsigned address = flag(in.at("probe_88")) ? 0x88u : 0x84u;
    const unsigned second = flag(in.at("probe_a0")) ? 0xa0u : 0x90u;
    out.fields.emplace_back("power_controllers", "Probed VRM addresses", "VRM_PARENT 0x781",
                            "0x" + deviceKey(address) + " 0x" + deviceKey(second));
    const auto &clocks = in.at("clock_readbacks");
    check(clocks.kind == Json::Array && clocks.items.size() == 2, "Expected CLK1 and CLK0 readings");
    for (unsigned i = 0; i < 2; ++i) {
        check(clocks.items[i].kind == Json::Number, "Expected numerical clock reading");
        out.fields.emplace_back(i ? "d1_6" : "d1_5", i ? "CLK0" : "CLK1", clocks.items[i].text,
                                boardQtNumber(boardQtToDouble(clocks.items[i].text)));
    }
    unsigned encoded = 0, offsetByte = 0, first = 0, extra = 0, last = 0;
    // legacy_quirk tr5_fallback_loadline_uses_fixed_88_a0: the local readers bypass the constructor's probes.
    bool complete = powerBlock(bus, in, address, "vcore", encoded) && powerBlock(bus, in, address, "offset", offsetByte)
                    && fallbackWord(bus, "ll88p0", 0x88, 0, first);
    if (complete && sixC) extra = uint(in.at("alternate_loadline_readback"), 65535);
    if (complete && !sixC) complete = fallbackWord(bus, "ll88p1", 0x88, 1, extra);
    if (complete) complete = fallbackWord(bus, "lla0p0", 0xa0, 0, last);
    const unsigned step = in.has("coefficient_flag") && uint(in.at("coefficient_flag"), 255) ? 10u : 5u;
    const unsigned voltage = encoded ? step * (49u + encoded) : 0u;
    const int offset = (offsetByte < 128 ? static_cast<int>(offsetByte) : static_cast<int>(offsetByte) - 256)
                       * static_cast<int>(step);
    // legacy_quirk tr5_fallback_zero_offset_displays_out_of_range_vcore: zero offset also selects the voltage.
    const bool useVoltage = (voltage >= 751 && voltage <= 2299) || offset == 0;
    const char *controls[] = {"label_8", "label_40", "label_20", "label_21", "label_27"};
    const char *labels[] = {"VCore", "VCore offset", "First load-line", "Second load-line", "Third load-line"};
    const std::array<std::string, 5> display{{std::to_string(useVoltage ? voltage : 0),
        std::to_string(useVoltage ? 0 : offset), std::to_string(first), std::to_string(extra), std::to_string(last)}};
    for (std::size_t i = 0; i < display.size(); ++i)
        out.fields.emplace_back(controls[i], labels[i], complete ? "Refresh" : "Previous display",
                                complete ? display[i] : oldValue(in, controls[i]));
    if (!complete || in.has("checkbox_readback"))
        out.fields.emplace_back("checkBox", "Enable", complete ? "Captured readback" : "Previous display",
                                complete ? (flag(in.at("checkbox_readback")) ? "true" : "false") : oldValue(in, "checkBox"));
}

void mb2(const Json &in, BoardPanelResult &out, PagedBus &bus, const std::map<std::string, std::string> *overrides) {
    out.panel = "tr5_mb2";
    const auto board = matchTr5Board(out.pciVendor, out.dmiProduct);
    check((out.board == "wrx90e" && board == Tr5Board::Wrx90e) || (out.board == "trx50" && board == Tr5Board::Trx50),
          "Expected named TR5 main window for the paged load-line Apply");
    const auto probe = static_cast<std::uint8_t>(uint(in.at("probe_status"), 255));
    const Tr5LoadlineSimulation routing(board, probe, {{Tr5LoadlineDevice(0), Tr5LoadlineDevice(0)}});
    const std::array<const char *, 2> edits{{"lineEdit_8", "lineEdit_13"}}, labels{{"label_20", "label_27"}};
    const Json &captureEdits = in.at("edits");
    check(captureEdits.kind == Json::Object && captureEdits.members.size() == 2, "Expected two TR5 load-line edits");
    if (overrides) for (const auto &edit : *overrides)
        check(edit.first == edits[0] || edit.first == edits[1], "Unknown TR5 load-line edit");
    std::array<std::string, 2> values;
    for (unsigned i = 0; i < 2; ++i) {
        (void)bus.target(routing.address(i));
        const auto &name = edits[i];
        values[i] = text(captureEdits.at(name));
        if (overrides && overrides->count(name)) values[i] = overrides->at(name);
        out.panelTextEdits.emplace_back(name, i ? "VCore1 LL" : "VCore0 LL", values[i]);
    }
    for (unsigned i = 0; i < 2 && bus.outcome == "returned"; ++i) {
        if (values[i].empty()) continue;
        const auto phase = "w" + std::to_string(i);
        bus.gate(phase, 0);
        // legacy_quirk tr5_loadline_refused_page_writes_old_page: the following word uses the physical latch.
        if (bus.issue(phase + "/page", routing.address(i), Operation::Select) &&
            bus.issue(phase + "/word", routing.address(i), Operation::WriteWord, tr5LoadlineWord(values[i])))
            bus.gate(phase, 2);
    }
    std::array<unsigned, 2> levels{{0, 0}};
    if (bus.outcome == "returned") {
        out.fields.emplace_back("pushButton_2", "Write", "EC mode " + std::to_string(bus.ecMode), "Applied!");
        // The original refresh publishes CLK1/CLK0 before either 0x28 reader.
        if (in.has("clock_snapshot")) {
            const auto &clock = in.at("clock_snapshot");
            decodeBoardClockGeneratorFields(clock, out, flag(clock.at("responds_at_d2")));
        }
        for (unsigned i = 0; i < 2; ++i) {
            const auto phase = "r" + std::to_string(i);
            bus.gate(phase, 0);
            if (!bus.issue(phase + "/page", routing.address(i), Operation::Select)
                || !bus.issue(phase + "/word", routing.address(i), Operation::ReadWord)
                || !bus.reached(phase + "/word/high")) break;
            const auto &device = bus.target(routing.address(i));
            levels[i] = tr5LoadlineLevel(device.words[device.page]);
            bus.gate(phase, 2);
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        const auto &d = bus.target(routing.address(i));
        out.fields.emplace_back(labels[i], i ? "VCore1 LL" : "VCore0 LL", "Refresh",
            bus.outcome == "returned" ? std::to_string(levels[i]) : oldValue(in, labels[i]));
        const auto key = deviceKey(routing.address(i));
        out.fields.emplace_back("page_" + key, "Selected page", "0x" + key, std::to_string(d.page));
        for (unsigned p = 0; p < 2; ++p)
            out.fields.emplace_back("word_" + key + "_" + std::to_string(p), "Stored load-line word",
                                     "0x" + key + "[0x28]", std::to_string(d.words[p]));
    }
}
} // namespace

void decodeR6Trx50A(const Json &in, BoardPanelResult &out, const std::map<std::string, std::string> *overrides) {
    check(text(in.at("source")) == "linux", "TR5 power path requires the original Linux capture format");
    const bool pagedApply = out.action == "paged-loadline-apply";
    check(pagedApply || (out.action == "fallback-power-refresh" && !overrides), "Unknown TR5 power action or edit");
    const auto operations = commandNames(pagedApply);
    PagedBus bus(in, out, operations, waitNames(operations, pagedApply));
    if (pagedApply) mb2(in, out, bus, overrides);
    else fallback(in, out, bus);
    out.fields.emplace_back("power_ec_mode", "Final EC mode", "EC[4,0]", std::to_string(bus.ecMode));
    out.fields.emplace_back("power_outcome", "Original execution", out.panel, bus.outcome);
    out.detail = bus.outcome;
}
} }
