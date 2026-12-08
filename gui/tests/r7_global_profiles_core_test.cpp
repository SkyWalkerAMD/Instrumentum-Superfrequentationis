// SPDX-License-Identifier: GPL-2.0-only
#include "board_panel.h"
#include "bounded_json.h"
#include "r7_global_profiles.h"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

namespace {
using namespace octool::core;
using capture_json::Json;
using Edits = std::map<std::string, std::string>;
unsigned checks = 0;

void expect(bool ok, const std::string &message) {
    ++checks;
    if (!ok) throw std::runtime_error(message);
}

Json parse(const std::string &text) { return capture_json::Parser(text).parse(); }
Json str(const std::string &text) { Json value; value.kind = Json::String; value.text = text; return value; }

Json document(const std::string &name) {
    const std::string path = __FILE__;
    std::ifstream stream(path.substr(0, path.find_last_of("/\\") + 1) + "../../" + name, std::ios::binary);
    expect(stream.is_open(), name);
    const std::string text{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    return capture_json::Parser(text, 256 * 1024, 32768).parse();
}

BoardPanelResult run(const std::string &action, std::uint16_t vendor, const Json &in, const Edits *overrides = nullptr) {
    BoardPanelResult r;
    r.board = "global";
    r.pciVendor = vendor;
    r.action = action;
    decodeR7GlobalProfiles(in, r, overrides);
    return r;
}

const BoardPanelField *find(const BoardPanelResult &r, const std::string &id) {
    const auto it = std::find_if(r.fields.begin(), r.fields.end(), [&](const BoardPanelField &f) { return f.control == id; });
    return it == r.fields.end() ? nullptr : &*it;
}

const BoardPanelField &get(const BoardPanelResult &r, const std::string &id) {
    const auto *f = find(r, id);
    expect(f != nullptr, "Missing field " + id);
    return *f;
}

void pair(const BoardPanelResult &r, const std::string &id, const std::string &raw, const std::string &display) {
    const auto &f = get(r, id);
    expect(f.raw == raw && f.display == display, "Unexpected readback for " + id);
}

std::string joined(const Json &list, int column = -1) {
    std::string text;
    for (const auto &item : list.items) {
        if (!text.empty()) text += ' ';
        text += column < 0 ? item.text : item.items.at(static_cast<std::size_t>(column)).text;
    }
    return text;
}

void listField(const BoardPanelResult &r, const std::string &id, const Json &expected, int column = -1) {
    pair(r, id, std::to_string(expected.items.size()), joined(expected, column));
}

void verifyProfileStep(const BoardPanelResult &r, std::size_t index, const Json &observation) {
    const auto prefix = "step_" + std::to_string(index + 1) + "_";
    const auto &events = observation.at("events");
    expect(get(r, prefix + "events").display == joined(events, 0), "CCX file operation ordering");
    for (const auto &event : events.items) {
        const auto &args = event.items;
        const auto &name = args[0].text;
        if (name == "dialog") {
            expect(get(r, prefix + "dialog").display == args[1].text, "CCX dialog caption");
            expect(get(r, prefix + "default").display == args[2].text, "Independent chooser default");
            expect(get(r, "profile_filter").display == args[3].text, "CCX file filter");
        } else if (name == "file") {
            expect(get(r, prefix + "selection").display == args[1].text, "CCX selected file name");
        } else if (name == "remember") {
            expect(get(r, prefix + "last_save_path").display == args[1].text, "Save remembers selected name before open");
        } else if (name == "open") {
            const bool opened = args[2].text == "true";
            pair(r, prefix + "open", args[1].text, opened ? "opened" : "failed");
            if (opened && args[1].text == "18") listField(r, prefix + "reads", observation.at("field_reads"));
            if (opened && args[1].text == "17") {
                listField(r, prefix + "rows", observation.at("signed_conversions"), 1);
                listField(r, prefix + "sets", observation.at("field_writes"), 0);
            }
            expect((find(r, prefix + "notice") != nullptr) == !opened, "Notice follows failed open");
        } else if (name == "flush") {
            expect(get(r, prefix + "flush").display == args[1].text, "Flush status");
        } else if (name == "notice") {
            pair(r, prefix + "notice", args[1].text, args[2].text);
            pair(r, prefix + "notice_buttons", args[3].text, "OK");
            pair(r, prefix + "notice_default", args[4].text, "NoButton");
            expect(get(r, prefix + "notice_parent").display == "cpufunctions", "CCX notice parent");
        }
    }
    expect(get(r, "last_save_path").display == observation.at("last_save_path").text, "Final remembered Save path");
    const auto &texts = observation.at("editor_text").items;
    expect(r.panelTextEdits.size() == texts.size() && texts.size() == 16, "CCX editor count");
    for (std::size_t i = 0; i < texts.size(); ++i) {
        const auto name = "cx" + std::to_string(i);
        pair(r, name, texts[i].text, texts[i].text);
        expect(r.panelTextEdits[i].control == name && r.panelTextEdits[i].value == texts[i].text &&
               r.panelTextEdits[i].label == "CCX" + std::to_string(i), "GUI form readback");
    }
    std::size_t file = 0;
    for (const auto &expected : observation.at("files").members)
        pair(r, "file_" + std::to_string(++file), expected.first, expected.second.text);
    expect(!find(r, "file_" + std::to_string(file + 1)), "No unexpected in-memory file");
}

unsigned originalProfiles() {
    const auto cases = document("docs/validation/r7-global-profiles-rea.json").at("fixtures");
    unsigned count = 0;
    for (const auto &entry : cases.members) {
        const auto &sample = entry.second;
        auto input = parse(R"({"edits":{},"files":{},"steps":[]})");
        const auto &editors = sample.at("initial_editor_text").items;
        for (std::size_t i = 0; i < editors.size(); ++i)
            input.members["edits"].members["cx" + std::to_string(i)] = editors[i];
        input.members["files"] = sample.at("initial_files");
        const auto &actions = sample.at("actions").items;
        for (std::size_t i = 0; i < actions.size(); ++i) {
            const auto &args = actions[i].items;
            auto step = parse("{}");
            step.members["operation"] = args[0];
            step.members["selection"] = args[1];
            step.members["open_allowed"] = args[2];
            if (args.size() > 3) step.members["flush_ok"] = args[3];
            input.members["steps"].items.push_back(step);
            const auto actual = run("ccx-profile-session", 0x1022, input);
            verifyProfileStep(actual, i, sample.at("observations").items.at(i));
            ++count;
        }
    }
    return count;
}

void verifyDialog(const BoardPanelResult &r, const Json &sample, bool windows) {
    std::string order, attributes;
    bool enteredRefresh = false, returnedRefresh = false, heldLocal = false, modal = false, returnedNotice = false;
    bool child = false, queued = false, maybeQuit = false;
    for (const auto &event : sample.at("events").items) {
        const auto &name = event.at("kind").text;
        if (!order.empty()) order += ' ';
        order += name;
        if (name == "dispatch") {
            pair(r, "slot", event.at("method").text, event.at("slot").text);
            expect(r.panel == event.at("owner").text, "Dispatch owner");
        } else if (name == "set-base-size") {
            expect(get(r, "temporary_base_size").display == event.at("width").text + "x" + event.at("height").text,
                   "Temporary box size");
        } else if (name == "information") {
            modal = true;
            expect(get(r, "notice_title").display == event.at("title").text &&
                   get(r, "notice_text").display == event.at("body").text &&
                   get(r, "notice_parent").display == event.at("parent").text, "Modal parent and message");
            pair(r, "notice_buttons", event.at("buttons").text, "OK");
            pair(r, "notice_requested_default", event.at("default_request").text, "NoButton");
        } else if (name == "modal-construct") {
            pair(r, "notice_icon", event.at("icon").text, "Information");
            expect(get(r, "notice_flags").display == event.at("window_flags").text, "Modal flags");
        } else if (name == "set-default-button") {
            pair(r, "notice_resolved_default", event.at("button").text, "OK");
        } else if (name == "modal-exec-return") {
            expect(get(r, "modal_result").display == event.at("result").text, "Modal return");
        } else if (name == "information-return") {
            returnedNotice = true;
            expect(get(r, "information_return").raw == event.at("button").text, "Information return");
        } else if (name == "temporary-box-construct") {
            heldLocal = true;
            expect(get(r, "temporary_parent").display == "none", "Temporary box parent");
        } else if (name == "temporary-box-destroy") heldLocal = false;
        else if (name == "refresh-enter") enteredRefresh = true;
        else if (name == "refresh-return") returnedRefresh = true;
        else if (name == "file-picker") {
            expect(get(r, "picker_title").display == event.at("title").text &&
                   get(r, "picker_default").display == event.at("initial").text &&
                   get(r, "picker_filter").display == event.at("filter").text &&
                   get(r, "picker_parent").display == event.at("parent").text &&
                   get(r, "picker_options").display == event.at("options").text &&
                   get(r, "selected_filter_output").display == event.at("selected_filter_output").text, "Profile picker");
        } else if (name == "file-open") {
            expect(get(r, "selected_file").display == event.at("selected").text, "Intel profile selection");
            pair(r, "file_open", event.at("mode").text, event.at("returned").text == "true" ? "opened" : "failed");
        } else if (name == "allocate-child") {
            child = true;
            expect(get(r, "allocation_bytes").display == (windows ? sample.at("windows_child_allocation").text :
                   event.at("bytes").text), "Edition-specific XOC allocation");
        } else if (name == "construct-child") {
            expect(get(r, "child").display == event.at("widget").text && get(r, "child_parent").display == "none",
                   "XOC window class and parent");
        } else if (name == "set-attribute") {
            if (!attributes.empty()) attributes += ' ';
            attributes += event.at("attribute").text;
        } else if (name == "delete-later") queued = true;
        else if (name == "maybe-quit") maybeQuit = true;
    }
    expect(get(r, "events").display == order && get(r, "outcome").display == sample.at("outcome").text, "Dialog order");
    expect((find(r, "notice_title") != nullptr) == modal &&
           (find(r, "information_return") != nullptr) == returnedNotice, "Dialog suspension boundary");
    if (r.action == "board-apply-notice") {
        expect(get(r, "refresh").display == (returnedRefresh ? "returned" : enteredRefresh ? "pending" : "not entered") &&
               get(r, "temporary_box").display == (heldLocal ? "alive" : "destroyed"), "Notice and refresh lifetime");
    }
    if (child) {
        expect(get(r, "attributes").raw == attributes && get(r, "delete_queued").display == (queued ? "true" : "false") &&
               get(r, "child_visible").display == (queued ? "false" : "true") &&
               get(r, "delete_on_close").display == (queued ? "false" : "true") &&
               get(r, "maybe_quit").display == (maybeQuit ? "true" : "false"), "XOC close disposition");
    }
}

unsigned originalDialogs() {
    const auto cases = document("docs/validation/r7-global-dialogs-rea.json").at("cases");
    unsigned count = 0;
    for (const auto &sample : cases.items) {
        const auto &entrance = sample.at("entrance").text;
        auto input = parse("{}");
        input.members["response"] = sample.at("response");
        if (entrance == "intel-xoc") {
            for (const char *edition : {"elf", "windows"}) {
                input.members["edition"] = str(edition);
                verifyDialog(run("intel-xoc-window", 0x8086, input), sample, input.at("edition").text == "windows");
                ++count;
            }
        } else if (entrance == "intel-load-profile") {
            verifyDialog(run("intel-profile-picker", 0x8086, input), sample, false);
            ++count;
        } else {
            input.members["source"] = str(entrance);
            verifyDialog(run("board-apply-notice", entrance == "tr5-fallback-apply" ? 0x1022 : 0x8086, input), sample, false);
            ++count;
        }
    }
    return count;
}

Json fixture(const char *suffix) { return document(std::string("analysis/fixtures/r7-global-profiles-") + suffix + ".json"); }

BoardPanelResult capture(const Json &root, const Edits *overrides = nullptr) {
    expect(root.at("board").text == "global" && root.at("schema").text == "1", "Global fixture envelope");
    const auto vendor = static_cast<std::uint16_t>(capture_json::uint(root.at("pci_vendor"), 65535));
    return run(root.at("action").text, vendor, root.at("inputs"), overrides);
}

unsigned fixtureAndEdits() {
    const auto fresh = capture(fixture("default"));
    expect(fresh.panelTextEdits.size() == 16 && get(fresh, "last_save_path").display.empty() && !find(fresh, "file_1"), "New form");
    for (const auto &e : fresh.panelTextEdits) expect(e.value.empty() && get(fresh, e.control).visible, "New empty editor");
    expect(get(fresh, "initial_tab").display == "0" && get(fresh, "profile_page").display == "CCX Profiles", "Initial tab and page");

    const auto roundtrip = fixture("roundtrip");
    const auto loaded = capture(roundtrip);
    pair(loaded, "cx0", "4400", "4400");
    pair(loaded, "cx1", "  +0042 ", "  +0042 ");
    const auto minusEight = std::string("\xe2\x88\x92") + "8";
    pair(loaded, "cx2", minusEight, minusEight);
    pair(loaded, "cx3", "4100", "4100");
    pair(loaded, "cx15", "-6", "-6");
    const Edits last{{"cx15", "+0015"}};
    const auto edited = capture(roundtrip, &last);
    pair(edited, "cx15", "+0015", "+0015");
    expect(get(edited, "file_2").raw == "profile.sav" && get(edited, "file_2").display ==
           "4400\n  +0042 \n" + minusEight + "\n4100\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n+0015\n",
           "Final edited virtual file");
    const auto replayed = capture(roundtrip);
    pair(replayed, "cx15", "-6", "-6");
    auto loadOnly = roundtrip;
    loadOnly.members["inputs"].members["steps"].items.pop_back();
    const Edits beforeLoad{{"cx0", "new first"}, {"cx1", "99"}, {"cx15", "-17"}};
    const auto loadedAfterTyping = capture(loadOnly, &beforeLoad);
    pair(loadedAfterTyping, "cx0", "new first", "new first");
    pair(loadedAfterTyping, "cx1", "  +0042 ", "  +0042 ");
    pair(loadedAfterTyping, "cx15", "-17", "-17");
    const auto hidden = capture(fixture("cancel"));
    expect(hidden.panelTextEdits.size() == 2 && !get(hidden, "cx15").visible, "ELF hidden suffix");
    pair(hidden, "cx15", "-15", "-15");
    pair(hidden, "step_2_notice", "Error", "Profile not loaded");
    pair(hidden, "step_3_notice", "..", "File not saved");
    expect(get(hidden, "step_2_last_save_path").display == "kept.sav" && get(hidden, "last_save_path").display.empty(),
           "Cancel path retention");
    expect(get(capture(fixture("notice")), "outcome").display == "presentation-complete", "Notice fixture");
    expect(get(capture(fixture("picker")), "outcome").display == "slot-returned", "Picker fixture");
    expect(get(capture(fixture("xoc")), "delete_queued").display == "true", "XOC fixture");
    const auto selected = run("intel-profile-picker", 0x8086, parse(R"({"response":"selected","file_name":"my example.pro"})"));
    pair(selected, "selected_file", "my example.pro", "my example.pro");
    expect(!find(selected, "notice_title") && get(selected, "outcome").display == "selected-file-continuation",
           "An available mock file reaches the parsing boundary");

    auto form = fixture("default");
    Edits all;
    for (unsigned i = 0; i < 16; ++i) all["cx" + std::to_string(i)] = std::to_string(4560 + i);
    const auto allEdits = capture(form, &all);
    for (const auto &e : all) pair(allEdits, e.first, e.second, e.second);
    unsigned cases = 11;
    for (const auto n : {2u, 8u, 10u, 14u}) {
        form.members["inputs"].members["elf_visible_ccx"] = parse(std::to_string(n));
        const auto view = capture(form);
        expect(view.panelTextEdits.size() == n, "Observed visible prefix");
        for (unsigned i = 0; i < 16; ++i) expect(get(view, "cx" + std::to_string(i)).visible == (i < n), "Visible CCX");
        ++cases;
    }
    return cases;
}

unsigned captureLimits() {
    auto input = parse(R"({"files":{},"steps":[]})");
    for (unsigned i = 0; i < 32; ++i) input.members["files"].members[std::to_string(i)] = str("");
    input.members["steps"].items.assign(32, parse(R"({"operation":"load","selection":""})"));
    const auto atCounts = run("ccx-profile-session", 0x1022, input);
    expect(get(atCounts, "file_32").display.empty() && get(atCounts, "step_32_open").display == "failed",
           "Maximum capture file and step counts");
    input = parse(R"({"files":{},"steps":[{"operation":"save","selection":"b.sav"}]})");
    input.members["files"].members["a.sav"] = str(std::string(32768, 'a'));
    Edits edits{{"cx0", std::string(32737, 'b')}};
    const auto atBytes = run("ccx-profile-session", 0x1022, input, &edits);
    expect(get(atBytes, "file_1").display.size() + get(atBytes, "file_2").display.size() == BoardPanelCaptureMaxBytes,
           "File contents fit exactly at the aggregate byte budget");
    return 2;
}

unsigned rejected() {
    unsigned count = 0;
    const auto reject = [&](const std::string &action, std::uint16_t vendor, const Json &input, const Edits *edits = nullptr) {
        try { run(action, vendor, input, edits); }
        catch (const std::invalid_argument &) { ++count; return; }
        throw std::runtime_error("Accepted malformed " + action);
    };
    const auto fresh = fixture("default").at("inputs");
    reject("ccx-profile-session", 0x8086, fresh);
    for (const char *bad : {R"({})", R"({"steps":{}})", R"({"steps":[],"edits":[]})",
            R"({"steps":[],"edits":{"cx16":"no such field"}})", R"({"steps":[],"edits":{"cx01":""}})",
            R"({"steps":[],"edits":{"cx0":7}})", R"({"steps":[],"edits":{"cx0":"a\nb"}})",
            R"({"steps":[],"files":[]})", R"({"steps":[],"files":{"":"empty name"}})",
            R"({"steps":[],"files":{"a":42}})", R"({"steps":[],"elf_visible_ccx":4})",
            R"({"steps":[],"elf_visible_ccx":17})", R"({"steps":[],"last_save_path":null})",
            R"({"steps":[],"reset":true})", R"({"steps":[{"operation":"copy","selection":"x"}]})",
            R"({"steps":[{"operation":"save"}]})", R"({"steps":[{"operation":"load","selection":99}]})",
            R"({"steps":[{"operation":"load","selection":"a","flush_ok":false}]})",
            R"({"steps":[{"operation":"save","selection":"a","open_allowed":0}]})",
            R"({"steps":[{"operation":"save","selection":"a","flush_ok":"false"}]})"})
        reject("ccx-profile-session", 0x1022, parse(bad));
    auto input = fresh;
    input.members["files"] = parse("{}");
    input.members["files"].members["long.sav"] = str(std::string(17, '\n'));
    reject("ccx-profile-session", 0x1022, input);
    input = parse(R"({"files":{},"steps":[{"operation":"save","selection":"b.sav"}]})");
    input.members["files"].members["a.sav"] = str(std::string(32768, 'a'));
    const Edits oversized{{"cx0", std::string(32738, 'b')}};
    reject("ccx-profile-session", 0x1022, input, &oversized);
    input = fresh;
    input.members["steps"].items.assign(33, parse(R"({"operation":"load","selection":""})"));
    reject("ccx-profile-session", 0x1022, input);
    input = fresh;
    input.members["files"] = parse("{}");
    for (unsigned i = 0; i < 33; ++i) input.members["files"].members[std::to_string(i)] = str("");
    reject("ccx-profile-session", 0x1022, input);
    const Edits hidden{{"cx15", "7"}}, invalid{{"cx16", "0"}};
    reject("ccx-profile-session", 0x1022, fixture("cancel").at("inputs"), &hidden);
    reject("ccx-profile-session", 0x1022, fresh, &invalid);
    input = fixture("notice").at("inputs");
    reject("board-apply-notice", 0x1022, input);
    reject("board-apply-notice", 0x8086, input, &invalid);
    input.members["source"] = str("w790-apply");
    reject("board-apply-notice", 0x8086, input);
    input.members["source"] = str("other-apply");
    reject("board-apply-notice", 0x8086, input);
    reject("intel-profile-picker", 0x1022, fixture("picker").at("inputs"));
    reject("intel-profile-picker", 0x8086, parse(R"({"response":"picker-pending","file_name":"x.pro"})"));
    reject("intel-profile-picker", 0x8086, parse(R"({"response":"selected","file_name":""})"));
    reject("intel-profile-picker", 0x8086, parse(R"({"response":"other"})"));
    reject("intel-xoc-window", 0x8086, parse(R"({"edition":"other","response":"accepted"})"));
    reject("intel-xoc-window", 0x8086, parse(R"({"edition":"elf","response":"other"})"));
    reject("intl-other", 0x8086, parse("{}"));
    return count;
}
}

int main() {
    try {
        const auto profiles = originalProfiles(), dialogs = originalDialogs();
        const auto samples = fixtureAndEdits(), limits = captureLimits(), invalid = rejected();
        std::cout << profiles << " original profile action readbacks, " << dialogs << " original dialog trace comparisons, "
                  << samples << " fixture and editor runs, " << limits << " accepted capture-limit cases, "
                  << invalid << " malformed capture rejections, "
                  << checks << " checks\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
