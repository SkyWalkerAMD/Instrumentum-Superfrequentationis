// SPDX-License-Identifier: GPL-2.0-only
#include "r7_wrx90_c.h"
#include "board_panel.h"
#include "board_qt_number.h"
#include "bounded_json.h"
#include "tr5_first_apply.h"
#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Edits = std::map<std::string, std::string>;

const char *truth(bool value) { return value ? "true" : "false"; }
const std::size_t labelCount = std::tuple_size<Tr5Mb2Readings>::value;
const std::size_t enableRead = labelCount + 1, enableSet = labelCount + 2;
}

Tr5Mb2Row tr5Mb2Row(std::size_t index) {
    const auto &rails = tr5FirstControls();
    if (index < rails.size()) {
        const auto &row = rails[index];
        return {row.control, row.label, row.readbackControl};
    }
    check(index < labelCount, "Unknown named TR5 readout");
    return index == 12 ? Tr5Mb2Row{"lineEdit_8", "VCore0 LL", "label_20"}
                       : Tr5Mb2Row{"lineEdit_13", "VCore1 LL", "label_27"};
}

Tr5Mb2View tr5Mb2InitialView() {
    Tr5Mb2View view;
    for (std::size_t i = 0; i < labelCount; ++i) {
        // legacy_quirk tr5_named_offset_readouts_initially_say_tmc (TRX50 D).
        view.labels[i] = i >= 8 && i <= 11 ? "TMC" : tr5Mb2Row(i).caption;
    }
    return view;
}

void publishTr5Mb2Readings(const Tr5Mb2Readings &readings, std::uint8_t enableByte,
                          std::size_t completedEvents, Tr5Mb2View &view, BoardPanelResult *output) {
    check(completedEvents <= enableSet, "Too many named TR5 publication events");
    const auto published = std::min(completedEvents, labelCount);
    for (std::size_t i = 0; i < labelCount; ++i) {
        const auto value = std::to_string(readings[i]);
        if (i < published) view.labels[i] = value;
        if (output) {
            const auto row = tr5Mb2Row(i);
            output->fields.emplace_back(row.label, row.caption, value, view.labels[i]);
        }
    }
    if (completedEvents == enableSet) view.checked = (enableByte & 8u) ? 1 : 0;
    if (output) {
        output->firstEnableReadback = completedEvents == enableSet ? view.checked : -1;
        output->fields.emplace_back("checkBox", "Enable", completedEvents >= enableRead ?
                                    std::to_string(enableByte) : "No current read return",
                                    view.checked < 0 ? "Unobserved" : truth(view.checked != 0));
        output->fields.emplace_back("published_labels", "Completed label setters", "QLabel::setText",
                                    std::to_string(published));
        output->fields.emplace_back("enable_read_returned", "Enable read returned", "EC[bank=2 reg=0x5d]",
                                    truth(completedEvents >= enableRead));
        output->fields.emplace_back("checkbox_setter_returned", "Enable setter returned",
                                    "QAbstractButton::setChecked", truth(completedEvents == enableSet));
    }
}

namespace {
struct Selector { unsigned voltage, offset, mode; };
struct Sample {
    std::array<Selector, 5> selectors;
    std::array<unsigned, 2> smb;
    std::array<unsigned, 4> loadline;
    std::array<double, 3> clocks;
    std::uint8_t enable;
};

void keys(const Json &v, std::initializer_list<const char *> allowed) {
    check(v.kind == Json::Object, "Expected a named TR5 capture object");
    for (const auto &member : v.members)
        check(std::find(allowed.begin(), allowed.end(), member.first) != allowed.end(),
              "Unknown named TR5 capture member");
}

const std::vector<Json> &array(const Json &v, std::size_t size) {
    check(v.kind == Json::Array && v.items.size() == size, "Unexpected number of named TR5 replies");
    return v.items;
}

bool boolean(const Json &v) {
    check(v.kind == Json::Boolean, "Expected a Boolean named TR5 probe");
    return v.text == "true";
}

Sample readSample(const Json &step) {
    keys(step, {"edits", "selectors", "smb", "loadline", "clocks", "enable", "stop_before"});
    Sample sample;
    const auto &selectors = array(step.at("selectors"), sample.selectors.size());
    for (std::size_t i = 0; i < selectors.size(); ++i) {
        const auto &s = array(selectors[i], 3);
        sample.selectors[i] = {capture_json::uint(s[0], 65535), capture_json::uint(s[1], 65535),
                               capture_json::uint(s[2], 255)};
    }
    const auto &smb = array(step.at("smb"), sample.smb.size());
    for (std::size_t i = 0; i < smb.size(); ++i) sample.smb[i] = capture_json::uint(smb[i], 255);
    const auto &levels = array(step.at("loadline"), sample.loadline.size());
    for (std::size_t i = 0; i < levels.size(); ++i) {
        sample.loadline[i] = capture_json::uint(levels[i], 8);
        check(sample.loadline[i] != 0, "Expected a captured load-line level from 1 to 8");
    }
    const auto &clocks = array(step.at("clocks"), sample.clocks.size());
    for (std::size_t i = 0; i < clocks.size(); ++i) {
        check(clocks[i].kind == Json::Number, "Expected a numeric clock getter reply");
        sample.clocks[i] = boardQtToDouble(clocks[i].text);
        check(std::isfinite(sample.clocks[i]), "Expected a finite clock getter reply");
    }
    sample.enable = static_cast<std::uint8_t>(capture_json::uint(step.at("enable"), 255));
    return sample;
}

struct Window {
    // The PE constructor initializes these members before entering Refresh.
    Tr5Mb2Readings cache{{0, 0, 1100, 1800, 0, 1100, 1000, 2400, 0, 0, 0, 0, 1, 1}};
    Tr5Mb2View view = tr5Mb2InitialView();
    std::array<std::string, 2> clocks;
    bool first = true;
};

void appendName(std::string &names, const std::string &name) {
    if (!names.empty()) names += ' ';
    names += name;
}

struct Refresh {
    explicit Refresh(const std::string &target) : stopBefore(target) {}
    const std::string stopBefore;
    bool stopped = false;
    std::string callbacks, queried, sampled;
    std::array<bool, 2> clockSet{{false, false}};
    // The Windows acquisition trace has one shared-publication entry. The
    // individual label setters have their own prefix count in the publisher.
    bool returned(const std::string &name, bool record = true) {
        if (stopped) return false;
        if (name == stopBefore) {
            stopped = true;
            return false;
        }
        if (record) appendName(callbacks, name);
        return true;
    }
};

Edits currentEdits(const Json &edits, const Edits *overrides, bool d2) {
    check(edits.kind == Json::Object, "Expected named TR5 edit texts");
    Edits values;
    for (std::size_t i = 0; i < labelCount; ++i) values.emplace(tr5Mb2Row(i).edit, "");
    const auto set = [&](const std::string &key, const std::string &value) {
        const bool clock = key == "d1_5" || (d2 && key == "d1_6");
        check(clock || values.count(key) != 0, "Unavailable named TR5 edit");
        values[key] = value;
    };
    for (const auto &entry : edits.members) {
        check(entry.second.kind == Json::String, "Expected text for a named TR5 edit");
        set(entry.first, entry.second.text);
    }
    std::size_t remaining = BoardPanelCaptureMaxBytes;
    if (overrides) for (const auto &entry : *overrides) {
        check(entry.second.size() <= remaining, "Named TR5 edits exceed the capture limit");
        remaining -= entry.second.size();
        set(entry.first, entry.second);
    }
    return values;
}

void sampleRail(const Tr5FirstControl &row, const Sample &sample, std::int32_t &cached, Refresh &call) {
    using Source = Tr5FirstSource;
    const std::string prefix = std::string(row.control) + "/";
    if (row.source == Source::Smb) {
        if (!call.returned(prefix + "smb/34/" + std::to_string(row.target))) return;
        const unsigned byte = sample.smb[row.target - 1u];
        const int magnitude = static_cast<int>(byte & 127u);
        const int delta = byte & 128u ? -magnitude : magnitude;
        cached = row.target == 1 ? 1000 + 5 * delta : 1800 + 10 * delta;
        return;
    }
    if (!call.returned(prefix + "select/" + std::to_string(row.target))) return;
    const auto &reply = sample.selectors[row.target];
    const bool offset = row.source == Source::Offset;
    const bool mc = row.source == Source::McVolt;
    const unsigned word = offset ? reply.offset : reply.voltage;
    // The native high-byte store replaces the entire old member. The scaled
    // candidate becomes visible in that same member before the mode returns.
    if (!call.returned(prefix + (offset ? "ec/9" : "ec/7"))) return;
    cached = static_cast<std::int32_t>(word & 0xff00u);
    if (!call.returned(prefix + (offset ? "ec/10" : "ec/8"))) return;
    const unsigned scaled = mc ? word * 125u / 32u : word * 5u + (!offset && word ? 245u : 0u);
    cached = static_cast<std::int32_t>(scaled);
    if (!offset && call.returned(prefix + "ec/5") && (reply.mode == 2 || reply.mode == 3))
        cached = mc ? 1100 : 0;
}

void acquire(const Sample &sample, const Edits &edits, bool d2, bool alternate, Window &window, Refresh &call) {
    const char *clockNames[] = {"d1_5", "d1_6"};
    for (std::size_t i = 0; i < window.clocks.size(); ++i) {
        const auto edit = edits.find(clockNames[i]);
        if (edit != edits.end()) window.clocks[i] = edit->second;
    }
    if (window.first) {
        if (!call.returned(d2 ? "clock/external1" : "clock/internal1")) return;
        window.clocks[0] = boardQtNumber(sample.clocks[d2 ? 0u : 2u]);
        call.clockSet[0] = true;
        if (d2) {
            if (!call.returned("clock/external0")) return;
            window.clocks[1] = boardQtNumber(sample.clocks[1]);
            call.clockSet[1] = true;
        }
    }
    // legacy_quirk tr5_windows_refresh_samples_only_nonempty_edits_after_first
    // PE 0xce68c2..0xce70ca. Each voltage and its offset select independently.
    static const std::size_t order[] = {0, 8, 1, 9, 4, 11, 2, 10, 5, 6, 3, 12, 13};
    const auto &rails = tr5FirstControls();
    for (const auto i : order) {
        if (call.stopped) break;
        if (i == 6 && !call.returned("mode/0/40/0")) break;
        if (i == 12 && (!call.returned("controller/new/0") || !call.returned("controller/new/1"))) break;
        const auto row = tr5Mb2Row(i);
        appendName(call.queried, row.edit);
        if (!window.first && edits.at(row.edit).empty()) continue;
        appendName(call.sampled, row.edit);
        if (i < rails.size()) sampleRail(rails[i], sample, window.cache[i], call);
        else {
            static const unsigned addresses[] = {0x88, 0xa0, 0xac, 0xb0};
            const auto slot = i - rails.size() + (alternate ? 2u : 0u);
            if (call.returned(std::string(row.edit) + "/loadline/" + std::to_string(addresses[slot])))
                window.cache[i] = static_cast<std::int32_t>(sample.loadline[slot]);
        }
    }
}

void finish(const Sample &sample, Window &window, Refresh &call, BoardPanelResult *output) {
    std::size_t published = 0;
    if (call.returned("shared/enter")) {
        while (published < labelCount && call.returned(std::string("label/") + tr5Mb2Row(published).label, false))
            ++published;
        if (call.returned("checkbox/read")) {
            ++published;
            if (call.returned("checkbox/set")) ++published;
        }
    }
    publishTr5Mb2Readings(window.cache, sample.enable, published, window.view, output);
    if (published == enableSet) {
        // PE 0xce746d is after setChecked and before both destructors.
        window.first = false;
        call.returned("controller/drop/1");
        call.returned("controller/drop/0");
    }
    check(call.stopBefore.empty() || call.stopped, "Requested callback is absent from this named TR5 refresh");
}
}

void decodeR7Wrx90C(const Json &inputs, BoardPanelResult &result, const Edits *overrides) {
    check(result.action == "mb2-named-refresh", "Expected the named TR5 Refresh action");
    keys(inputs, {"original_os", "responds_at_d2", "responds_at_6c", "refreshes"});
    check(capture_json::equals(inputs.at("original_os"), Json::String, "windows"),
          "The edit-gated named TR5 refresh requires the Windows edition");
    const bool d2 = boolean(inputs.at("responds_at_d2")), alternate = boolean(inputs.at("responds_at_6c"));
    const auto &history = inputs.at("refreshes");
    check(history.kind == Json::Array && !history.items.empty() && history.items.size() <= 32,
          "Expected a history of 1 to 32 named TR5 refreshes starting at construction");
    result.panel = "tr5_mb2";
    Window window;
    for (std::size_t index = 0; index < history.items.size(); ++index) {
        const auto &step = history.items[index];
        const bool last = index + 1 == history.items.size();
        const auto sample = readSample(step);
        const auto edits = currentEdits(step.at("edits"), last ? overrides : nullptr, d2);
        std::string stop;
        if (step.has("stop_before")) {
            const auto &request = step.at("stop_before");
            check(last && request.kind == Json::String && !request.text.empty(),
                  "A pending callback must name a boundary in the last refresh");
            stop = request.text;
        }
        Refresh call(stop);
        const bool firstOnEntry = window.first;
        acquire(sample, edits, d2, alternate, window, call);
        if (last) {
            const char *names[] = {"d1_5", "d1_6"};
            const char *captions[] = {"CLK1", "CLK0"};
            for (std::size_t i = 0; i < window.clocks.size(); ++i) {
                const bool visible = i == 0 || d2;
                result.fields.emplace_back(names[i], captions[i], call.clockSet[i] ?
                                           "QLineEdit::setText" : "Previous edit", window.clocks[i], visible);
                if (visible) result.panelTextEdits.emplace_back(names[i], captions[i], window.clocks[i]);
            }
            for (std::size_t i = 0; i < labelCount; ++i) {
                const auto row = tr5Mb2Row(i);
                result.panelTextEdits.emplace_back(row.edit, row.caption, edits.at(row.edit));
            }
        }
        finish(sample, window, call, last ? &result : nullptr);
        if (last) {
            result.fields.emplace_back("first_refresh", "First-refresh gate", truth(firstOnEntry), truth(window.first));
            result.fields.emplace_back("queried_edits", "Edit texts queried", "QLineEdit::text", call.queried);
            result.fields.emplace_back("sampled_edits", "Edit-gated samples started", "Native acquisition order", call.sampled);
            result.fields.emplace_back("callback_order", "Returned callbacks", "Acquisition and shared publication", call.callbacks);
            result.fields.emplace_back("completed_refreshes", "Returned refreshes", "Same panel instance",
                                       std::to_string(index + (call.stopped ? 0u : 1u)));
            result.detail = call.stopped ? "Refresh paused before " + stop :
                                         "Named TR5 refresh returned after both load-line controllers were released.";
        }
    }
}
} }
