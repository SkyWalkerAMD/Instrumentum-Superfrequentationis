// SPDX-License-Identifier: GPL-2.0-only
#include "r7_global_profiles.h"
#include "board_panel.h"
#include "board_qt_integer.h"
#include "bounded_json.h"
#include <algorithm>
#include <array>
#include <initializer_list>
#include <utility>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Edits = std::map<std::string, std::string>;

bool oneOf(const std::string &value, std::initializer_list<const char *> allowed) {
    return std::find(allowed.begin(), allowed.end(), value) != allowed.end();
}

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected a profile or dialog capture object");
    for (const auto &member : object.members)
        check(oneOf(member.first, allowed), "Unknown profile or dialog capture member");
}

const std::string &stringValue(const Json &value) {
    check(value.kind == Json::String, "Expected profile or dialog text");
    return value.text;
}

void singleLine(const std::string &value) {
    check(value.size() <= BoardPanelCaptureMaxBytes && value.find('\0') == std::string::npos &&
          value.find_first_of("\r\n") == std::string::npos, "Expected a single line of profile text");
}

bool flag(const Json &object, const char *name) {
    if (!object.has(name)) return true;
    const auto &value = object.at(name);
    check(value.kind == Json::Boolean, "Expected a boolean profile file response");
    return value.text == "true";
}

void field(BoardPanelResult &r, const std::string &id, const std::string &label, const std::string &value) {
    r.fields.emplace_back(id, label, value, value);
}

void appendWord(std::string &list, const std::string &word) {
    if (!list.empty()) list += ' ';
    list += word;
}

std::string cx(std::size_t index) { return "cx" + std::to_string(index); }
std::string ccxCaption(std::size_t index) { return "CCX" + std::to_string(index); }

struct Profile {
    std::array<std::string, 16> editors;
    std::map<std::string, std::string> files;
    std::string lastSavePath;
    std::size_t visible = 16;
};

void edit(Profile &profile, const std::string &name, const std::string &value, std::size_t count) {
    singleLine(value);
    for (std::size_t i = 0; i < count; ++i) {
        if (name == cx(i)) {
            profile.editors[i] = value;
            return;
        }
    }
    throw std::invalid_argument("Unknown or hidden CCX profile editor");
}

std::vector<std::string> logicalLines(const std::string &contents) {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start < contents.size()) {
        check(lines.size() < 16, "A CCX profile capture accepts at most 16 logical lines");
        const auto lf = contents.find('\n', start);
        const auto end = lf == std::string::npos ? contents.size() : lf;
        auto line = contents.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        singleLine(line);
        lines.push_back(std::move(line));
        start = end == contents.size() ? end : end + 1;
    }
    return lines;
}

void storeFile(Profile &profile, const std::string &name, const std::string &contents) {
    // The capture owns every name and byte. A name is only a key in this map.
    singleLine(name);
    check(!name.empty(), "Expected a named in-memory CCX profile");
    check(profile.files.count(name) || profile.files.size() < 32, "Too many in-memory CCX profiles");
    std::size_t bytes = contents.size();
    for (const auto &existing : profile.files)
        if (existing.first != name) bytes += existing.second.size();
    check(bytes <= BoardPanelCaptureMaxBytes, "In-memory CCX profile contents exceed the capture budget");
    profile.files[name] = contents;
}

void saveProfile(Profile &profile, BoardPanelResult &r, const std::string &prefix, bool flushed) {
    std::string contents, reads;
    unsigned getters = 0;
    for (std::size_t i = 0; i < profile.editors.size(); ++i) {
        const auto &text = profile.editors[i];
        appendWord(reads, cx(i));
        ++getters;
        if (!text.empty()) {
            appendWord(reads, cx(i));
            ++getters;
        }
        contents += text.empty() ? "0" : text;
        contents += '\n';
    }
    storeFile(profile, profile.lastSavePath, contents);
    r.fields.emplace_back(prefix + "reads", "Editor text getters", std::to_string(getters), reads);
    field(r, prefix + "flush", "Mock file flush returned", flushed ? "true" : "false");
}

void loadProfile(Profile &profile, BoardPanelResult &r, const std::string &prefix, const std::string &name) {
    const auto lines = logicalLines(profile.files.at(name));
    std::string conversions, setters;
    unsigned updated = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const auto number = boardQtEditNumber(lines[i], true);
        appendWord(conversions, std::to_string(number));
        if (number != 0) {
            profile.editors[i] = lines[i];
            appendWord(setters, cx(i));
            ++updated;
        }
    }
    r.fields.emplace_back(prefix + "rows", "Signed conversions in line order", std::to_string(lines.size()), conversions);
    r.fields.emplace_back(prefix + "sets", "Editors updated in order", std::to_string(updated), setters);
}

void runProfileStep(const Json &step, Profile &profile, BoardPanelResult &r, const std::string &prefix) {
    keys(step, {"operation", "selection", "open_allowed", "flush_ok"});
    const auto &operation = stringValue(step.at("operation"));
    const auto &selection = stringValue(step.at("selection"));
    singleLine(selection);
    check(oneOf(operation, {"save", "load"}), "Unknown CCX profile operation");
    const bool saving = operation == "save";
    check(saving || !step.has("flush_ok"), "Only a CCX profile save has a flush response");
    const bool allowed = flag(step, "open_allowed"), flushed = flag(step, "flush_ok");
    field(r, prefix + "dialog", "File chooser", saving ? "Save Profile" : "Load Profile");
    field(r, prefix + "default", "Suggested file name", "profile.sav");
    field(r, prefix + "selection", "File chooser result", selection);
    // cpufunctions caches each Save chooser result even when opening that name fails.
    if (saving) profile.lastSavePath = selection;
    field(r, prefix + "last_save_path", "Remembered save path", profile.lastSavePath);
    const bool opened = allowed && !selection.empty() && (saving || profile.files.count(selection));
    r.fields.emplace_back(prefix + "open", "QFile open mode and result", saving ? "18" : "17",
                          opened ? "opened" : "failed");
    std::string events = saving ? "dialog file remember open" : "dialog file open";
    if (!opened) {
        r.fields.emplace_back(prefix + "notice", "Information title and message", saving ? ".." : "Error",
                              saving ? "File not saved" : "Profile not loaded");
        field(r, prefix + "notice_parent", "Information parent", "cpufunctions");
        r.fields.emplace_back(prefix + "notice_buttons", "Information buttons", "1024", "OK");
        r.fields.emplace_back(prefix + "notice_default", "Requested default button", "0", "NoButton");
        events += " notice";
    } else if (saving) {
        saveProfile(profile, r, prefix, flushed);
        events += " flush close";
    } else {
        loadProfile(profile, r, prefix, selection);
        events += " close";
    }
    field(r, prefix + "events", "File operation order", events);
}

void profileSession(const Json &in, BoardPanelResult &r, const Edits *overrides) {
    keys(in, {"edits", "last_save_path", "files", "steps", "elf_visible_ccx"});
    check(r.pciVendor == 0x1022, "CCX Profiles requires the AMD capture vendor");
    Profile profile;
    if (in.has("elf_visible_ccx")) {
        const auto n = capture_json::uint(in.at("elf_visible_ccx"), 16);
        check(n == 2 || n == 8 || n == 10 || n == 14, "Unknown ELF CCX visibility observation");
        profile.visible = n;
    }
    if (in.has("last_save_path")) {
        profile.lastSavePath = stringValue(in.at("last_save_path"));
        singleLine(profile.lastSavePath);
    }
    if (in.has("edits")) {
        const auto &edits = in.at("edits");
        check(edits.kind == Json::Object, "Expected captured CCX edits");
        for (const auto &entry : edits.members)
            edit(profile, entry.first, stringValue(entry.second), profile.editors.size());
    }
    if (in.has("files")) {
        const auto &files = in.at("files");
        check(files.kind == Json::Object, "Expected in-memory CCX files");
        for (const auto &entry : files.members) {
            const auto &contents = stringValue(entry.second);
            logicalLines(contents);
            storeFile(profile, entry.first, contents);
        }
    }

    r.panel = "cpufunctions";
    field(r, "window_title", "Window title", "CPU Functions");
    field(r, "initial_tab", "Tab index selected at construction", "0");
    field(r, "profile_page", "Profile page", "CCX Profiles");
    field(r, "profile_filter", "Save and Load file filter", "Profiles (*.sav)");
    field(r, "editor_visibility", "CCX profile editor visibility",
          in.has("elf_visible_ccx") ? "ELF constructor operand " + std::to_string(profile.visible) : "full capture form");
    const auto &steps = in.at("steps");
    check(steps.kind == Json::Array && steps.items.size() <= 32, "Expected at most 32 CCX profile steps");
    // Replay earlier clicks first. GUI edits apply to the form at the last click,
    // or directly to the displayed form when the capture contains no clicks.
    for (std::size_t i = 0; i + 1 < steps.items.size(); ++i) {
        runProfileStep(steps.items[i], profile, r, "step_" + std::to_string(i + 1) + "_");
    }
    if (overrides) {
        for (const auto &entry : *overrides) edit(profile, entry.first, entry.second, profile.visible);
    }
    if (!steps.items.empty())
        runProfileStep(steps.items.back(), profile, r, "step_" + std::to_string(steps.items.size()) + "_");
    for (std::size_t i = 0; i < profile.editors.size(); ++i) {
        const bool visible = i < profile.visible;
        const auto &text = profile.editors[i];
        r.fields.emplace_back(cx(i), ccxCaption(i), text, text, visible);
        if (visible) r.panelTextEdits.emplace_back(cx(i), ccxCaption(i), text);
    }
    field(r, "last_save_path", "Remembered save path", profile.lastSavePath);
    std::size_t index = 0;
    for (const auto &file : profile.files)
        r.fields.emplace_back("file_" + std::to_string(++index), "In-memory file name and contents", file.first, file.second);
    r.detail = "CCX Profiles replays the selected files in memory and reads back all 16 editors.";
}

bool presentNotice(BoardPanelResult &r, std::string &events, const std::string &response,
                   const char *title, const char *body) {
    field(r, "notice_parent", "Information parent", r.panel);
    field(r, "notice_title", "Information title", title);
    field(r, "notice_text", "Information message", body);
    r.fields.emplace_back("notice_icon", "Message box icon", "1", "Information");
    field(r, "notice_flags", "Modal window flags", "259");
    r.fields.emplace_back("notice_buttons", "Buttons", "1024", "OK");
    r.fields.emplace_back("notice_requested_default", "Requested default button", "0", "NoButton");
    r.fields.emplace_back("notice_resolved_default", "Resolved default button", "1024", "OK");
    events += " information modal-construct add-button set-default-button modal-exec";
    if (oneOf(response, {"hold", "cancel-hold"})) return false;
    if (oneOf(response, {"hold-then-acknowledge", "cancel-then-acknowledge"})) events += " suspend resume";
    const bool cancelled = response == "exec-minus-one";
    field(r, "modal_result", "Modal execution result", cancelled ? "-1" : "1");
    r.fields.emplace_back("information_return", "Returned standard button",
                          cancelled ? "4194304" : "1024", cancelled ? "Cancel" : "OK");
    events += " modal-exec-return modal-destroy information-return";
    return true;
}

void publishDialog(BoardPanelResult &r, const std::string &events, const std::string &outcome) {
    field(r, "events", "Ordered presentation events", events);
    field(r, "outcome", "Presentation boundary", outcome);
}

void boardNotice(const Json &in, BoardPanelResult &r) {
    keys(in, {"source", "response"});
    const auto &source = stringValue(in.at("source")), &response = stringValue(in.at("response"));
    check(oneOf(source, {"w790-apply", "w890-apply", "tr5-fallback-apply"}), "Unknown Apply notice source");
    const bool tr5 = source == "tr5-fallback-apply", w790 = source == "w790-apply";
    check(r.pciVendor == (tr5 ? 0x1022 : 0x8086), "Apply notice source disagrees with capture vendor");
    check(oneOf(response, {"acknowledge", "hold", "exec-minus-one", "refresh-pending"}) ||
          (source == "w890-apply" && response == "hold-then-acknowledge"), "Unknown Apply notice response");
    r.panel = tr5 ? "tr5_mb" : w790 ? "w790_mb" : "w890_mb";
    r.fields.emplace_back("slot", "Qt method and slot", w790 ? "1" : "2",
                          w790 ? "on_pushButton_clicked" : "on_pushButton_2_clicked");
    field(r, "temporary_parent", "Caller-local message box parent", "none");
    field(r, "temporary_base_size", "Caller-local base size", "600x600");
    std::string events = "dispatch presentation-slice temporary-box-construct set-base-size";
    const bool returned = presentNotice(r, events, response, "Write", "Applied!");
    const bool refreshed = returned && response != "refresh-pending";
    if (returned) events += " refresh-enter";
    if (refreshed) events += " refresh-return temporary-box-destroy";
    field(r, "refresh", "Panel refresh", refreshed ? "returned" : returned ? "pending" : "not entered");
    field(r, "temporary_box", "Caller-local message box", refreshed ? "destroyed" : "alive");
    publishDialog(r, events, refreshed ? "presentation-complete" : returned ? "waiting-for-refresh" : "waiting-for-notice");
    r.detail = "The Apply presentation begins at its original notice and observes the panel refresh boundary.";
}

void intelPicker(const Json &in, BoardPanelResult &r) {
    keys(in, {"response", "file_name"});
    const auto &response = stringValue(in.at("response"));
    check(oneOf(response, {"cancel", "unavailable", "selected", "cancel-hold", "picker-pending", "cancel-then-acknowledge"}),
          "Unknown Intel Load Profile response");
    const bool named = oneOf(response, {"unavailable", "selected"});
    check(named || !in.has("file_name"), "This file picker response has no file name");
    const std::string name = in.has("file_name") ? stringValue(in.at("file_name")) : named ? "fixture.pro" : "";
    singleLine(name);
    check(!named || !name.empty(), "Expected a nonempty mock picker file name");
    r.panel = "intel_ctl";
    r.fields.emplace_back("slot", "Qt method and slot", "16", "on_pushButton_12_clicked");
    field(r, "picker_parent", "File picker parent", r.panel);
    field(r, "picker_title", "File picker title", "Load Profile");
    field(r, "picker_default", "Suggested file name", "profile.pro");
    field(r, "picker_filter", "File picker filter", "Profiles (*.pro)");
    field(r, "picker_options", "File picker options", "0");
    field(r, "selected_filter_output", "Selected filter output", "false");
    std::string events = "dispatch file-picker", outcome = "waiting-for-file-picker";
    if (response != "picker-pending") {
        if (response == "cancel-then-acknowledge") events += " suspend resume";
        events += " file-picker-return file-open";
        field(r, "selected_file", "File picker result", name);
        const bool opened = response == "selected";
        r.fields.emplace_back("file_open", "QFile open mode and result", "17", opened ? "opened" : "failed");
        if (opened) outcome = "selected-file-continuation";
        else if (presentNotice(r, events, response, "Error", "Profile not loaded")) {
            events += " file-destroy";
            outcome = "slot-returned";
        } else outcome = "waiting-for-notice";
    }
    publishDialog(r, events, outcome);
    r.detail = "Intel Controls replays the file picker and the observed QFile open result.";
}

void intelWindow(const Json &in, BoardPanelResult &r) {
    keys(in, {"edition", "response"});
    const auto &edition = stringValue(in.at("edition")), &response = stringValue(in.at("response"));
    check(oneOf(edition, {"elf", "windows"}), "Unknown XOC window edition");
    check(oneOf(response, {"open", "accepted", "ignored", "last-window", "ignore-then-accept"}), "Unknown XOC close response");
    r.panel = "intel_ctl";
    r.fields.emplace_back("slot", "Qt method and slot", "13", "on_pushButton_9_clicked");
    field(r, "child", "Window class", "adl_xoc");
    field(r, "child_parent", "Window parent", "none");
    field(r, "allocation_bytes", "Window allocation in bytes", edition == "elf" ? "4184" : "4160");
    r.fields.emplace_back("attributes", "Attributes set after show", "76 55", "WA_QuitOnClose WA_DeleteOnClose");
    std::string events = "dispatch allocate-child construct-child show set-attribute set-attribute secondary-slot-return";
    if (oneOf(response, {"ignored", "ignore-then-accept"})) events += " close-event close-handler-return close-return";
    const bool closed = !oneOf(response, {"open", "ignored"}), last = response == "last-window";
    if (closed) {
        events += " close-event close-handler-return hide enumerate-top-level";
        if (last) events += " last-window-closed maybe-quit";
        events += " delete-later close-return";
    }
    field(r, "child_visible", "Child visible", closed ? "false" : "true");
    field(r, "delete_on_close", "Delete-on-close attribute remaining", closed ? "false" : "true");
    field(r, "delete_queued", "Deferred deletion queued", closed ? "true" : "false");
    field(r, "maybe_quit", "Qt maybeQuit called", last ? "true" : "false");
    publishDialog(r, events, "slot-returned");
    r.detail = "Intel Controls opens the parentless XOC window and observes its close-event disposition.";
}
}

void decodeR7GlobalProfiles(const Json &in, BoardPanelResult &r, const Edits *overrides) {
    check(r.board == "global", "Expected a global profile or dialog capture");
    if (r.action == "ccx-profile-session") {
        profileSession(in, r, overrides);
        return;
    }
    check(!overrides || overrides->empty(), "This dialog has no CCX profile editors");
    if (r.action == "board-apply-notice") {
        boardNotice(in, r);
        return;
    }
    check(r.pciVendor == 0x8086, "Intel Controls dialogs require the Intel capture vendor");
    if (r.action == "intel-profile-picker") intelPicker(in, r);
    else if (r.action == "intel-xoc-window") intelWindow(in, r);
    else throw std::invalid_argument("Unknown global profile or dialog action");
}
} }
