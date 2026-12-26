// SPDX-License-Identifier: GPL-2.0-only
#include "r7_wrx90_d.h"
#include "board_panel.h"
#include "bounded_json.h"
#include <algorithm>
#include <initializer_list>

namespace octool { namespace core {
namespace {
using capture_json::Json;
using capture_json::check;
using Operation = EcramViewerOperation;
using Edits = std::map<std::string, std::string>;
constexpr unsigned periodMs = 2000;
// Capture format limits, independent of the original GUI's uptime or window count.
constexpr unsigned maxClockMs = 60000, maxWindows = 16, maxEvents = 128;

enum class Phase { Shown, DeletePending, Destroyed };
enum class Reader { Absent, AtSweep, FinishedAfterSweep, ReturnedWithoutSweep };
struct Window {
    Phase phase = Phase::Shown;
    Reader reader = Reader::Absent;
    unsigned nextTimeout = 0, callbacks = 0, lastTimeout = 0;
    std::string bank = "0", offset, value;
};

const char *phaseName(Phase phase) {
    switch (phase) {
    case Phase::Shown: return "shown";
    case Phase::DeletePending: return "delete-pending";
    case Phase::Destroyed: return "destroyed";
    }
    throw std::invalid_argument("Unknown viewer state");
}

const char *readerName(Reader reader) {
    switch (reader) {
    case Reader::Absent: return "absent";
    case Reader::AtSweep: return "at-sweep";
    case Reader::FinishedAfterSweep: return "finished-after-sweep";
    case Reader::ReturnedWithoutSweep: return "returned-without-sweep";
    }
    throw std::invalid_argument("Unknown viewer reader state");
}

const char *truth(bool value) { return value ? "true" : "false"; }

void editWindow(Window &window, const Edits &fields) {
    check(window.phase == Phase::Shown, "Only a shown RW ECRAM viewer has editable controls");
    for (const auto &field : fields) {
        check(field.second.size() <= BoardPanelCaptureMaxBytes, "RW ECRAM edit exceeds the capture limit");
        if (field.first == "lineEdit_3") window.bank = field.second;
        else if (field.first == "lineEdit") window.offset = field.second;
        else if (field.first == "lineEdit_2") window.value = field.second;
        else throw std::invalid_argument("Expected Bank Hex, Offset Hex or Value Hex text");
    }
}

struct Child {
    const char *name, *label, *raw, *text;
    const std::string Window::*edited;
};
// Ui_rw_ecram's eight control slots in both editions. Each rectangle is x,y width x height.
const Child children[] = {
    {"lineEdit_2", "Value Hex", "QLineEdit (630,20 113x25)", "", &Window::value},
    {"label", "Offset caption", "QLabel (250,20 101x21)", "Offset Hex", nullptr},
    {"textBrowser", "EC RAM grid", "QTextBrowser (20,60 1331x721)", "", nullptr},
    {"label_2", "Value caption", "QLabel (510,20 101x21)", "Value Hex", nullptr},
    {"pushButton_2", "Button caption", "QPushButton (780,20 89x25)", "Write", nullptr},
    {"lineEdit", "Offset Hex", "QLineEdit (370,20 113x25)", "", &Window::offset},
    {"label_3", "Bank caption", "QLabel (20,20 101x21)", "Bank Hex", nullptr},
    {"lineEdit_3", "Bank Hex", "QLineEdit (130,20 91x21)", "", &Window::bank}
};

class Lifecycle {
    const bool windows;
    unsigned now = 0;
    bool run = true, complete = true;
    std::vector<Window> windowsOpened;
    std::string trace;

    void record(unsigned id, const std::string &event) {
        if (!trace.empty()) trace += '\n';
        trace += std::to_string(id) + " " + event;
    }

    Window &windowAt(unsigned id) {
        check(id > 0 && id <= windowsOpened.size(), "Unknown RW ECRAM window number");
        return windowsOpened[id - 1];
    }

    void open() {
        check(windowsOpened.size() < maxWindows, "Too many RW ECRAM windows in this capture");
        windowsOpened.emplace_back();
        const auto id = static_cast<unsigned>(windowsOpened.size());
        auto &window = windowsOpened.back();
        window.nextTimeout = now + periodMs;
        record(id, "constructTopLevel");
        if (windows) record(id, "threadCtor");
        else record(id, "constructTimer viewer");
        record(id, "title Form");
        record(id, "connectSlotsByName");
        if (windows) record(id, "constructTimer unparented");
        record(id, windows ? "title RW ECRAM" : "title RW IOPort");
        record(id, "initialBankMock 0");
        record(id, "connect timeout() refreshit()");
        record(id, "startTimer 2000");
        if (windows) record(id, "startThread 7");
        record(id, "show");
        record(id, "attribute 76 WA_QuitOnClose");
        record(id, "attribute 55 WA_DeleteOnClose");
        if (windows) {
            // legacy_quirk rw_ecram_windows_reopen_keeps_reader_stopped.
            // Reader entry clears completion. A clear run gate returns immediately.
            complete = false;
            if (run) {
                window.reader = Reader::AtSweep;
                record(id, "readerAtSweep");
            } else {
                window.reader = Reader::ReturnedWithoutSweep;
                complete = true;
                record(id, "readerReturnedWithoutSweep");
            }
        }
    }

    void advance(unsigned toMs) {
        check(toMs >= now && toMs <= maxClockMs, "Expected a monotonic viewer clock within 60000 ms");
        // The capture explicitly supplies its delete boundary. Until then the
        // original close handler has neither disconnected nor killed the timer.
        for (;;) {
            unsigned next = toMs + 1;
            for (const auto &window : windowsOpened)
                if (window.phase != Phase::Destroyed) next = std::min(next, window.nextTimeout);
            if (next > toMs) break;
            for (unsigned i = 0; i < windowsOpened.size(); ++i) {
                auto &window = windowsOpened[i];
                if (window.phase != Phase::Destroyed && window.nextTimeout == next) {
                    ++window.callbacks;
                    window.lastTimeout = next;
                    window.nextTimeout += periodMs;
                    record(i + 1, "refreshBoundary " + std::to_string(next));
                }
            }
        }
        now = toMs;
    }

    void close(unsigned id, Window &window) {
        check(window.phase == Phase::Shown, "Expected a shown viewer for the close event");
        record(id, "closeEvent");
        window.phase = Phase::DeletePending;
        record(id, "acceptedCloseInQtModel");
        record(id, windows ? "deferredDeleteScheduledInQtModel" : "deleteLaterFromELFCloseHelper");
    }

    void destroy(unsigned id, Window &window) {
        check(window.phase == Phase::DeletePending, "Expected an accepted viewer close before deletion");
        record(id, "disconnect timeout() refreshit()");
        if (windows) {
            run = false;
            record(id, "clearSharedRun");
            // Each reader at the opaque sweep boundary completes before the
            // original deleting destructor resumes in this controlled schedule.
            for (unsigned i = 0; i < windowsOpened.size(); ++i) {
                if (windowsOpened[i].reader == Reader::AtSweep) {
                    windowsOpened[i].reader = Reader::FinishedAfterSweep;
                    complete = true;
                    record(i + 1, "readerFinishedAfterMockSweep");
                }
            }
        }
        record(id, "killTimer");
        record(id, "destroyTimer");
        record(id, "releaseTimer");
        record(id, "releaseUi");
        if (windows) record(id, "threadDtor");
        record(id, "destroyWidget");
        record(id, "releaseWindow");
        window.phase = Phase::Destroyed;
    }

public:
    explicit Lifecycle(EcramViewerEdition edition) : windows(edition == EcramViewerEdition::Windows) {
        check(windows || edition == EcramViewerEdition::Linux, "Unknown RW ECRAM original edition");
    }

    void apply(const EcramViewerEvent &event) {
        const auto op = event.operation;
        check(op == Operation::Advance || event.toMs == 0, "Only a clock advance accepts a timestamp");
        check(op == Operation::Edit || event.fields.empty(), "Only a viewer edit accepts text fields");
        if (op == Operation::Open || op == Operation::Advance) {
            check(event.window == 0, "Opening and advancing do not select a viewer");
            if (op == Operation::Open) open();
            else advance(event.toMs);
            return;
        }
        auto &window = windowAt(event.window);
        switch (op) {
        case Operation::Edit:
            check(!event.fields.empty(), "Expected at least one viewer edit");
            editWindow(window, event.fields);
            record(event.window, "editFieldsInQtModel");
            return;
        case Operation::OtherTimer:
            check(window.phase != Phase::Destroyed, "Expected an active viewer timer");
            record(event.window, "otherTimerIdIgnored");
            return;
        case Operation::Close: close(event.window, window); return;
        case Operation::Delete: destroy(event.window, window); return;
        default: throw std::invalid_argument("Unknown RW ECRAM viewer operation");
        }
    }

    void publish(unsigned id, BoardPanelResult &result, const Edits *overrides) {
        const auto &captured = windowAt(id);
        auto window = captured;
        if (overrides && !overrides->empty()) editWindow(window, *overrides);
        const bool shown = window.phase == Phase::Shown;
        result.panel = "rw_ecram";
        auto &fields = result.fields;
        fields.emplace_back("window_number", "Viewer", "Opening order", std::to_string(id));
        fields.emplace_back("window_count", "Windows opened", "Menu invocations", std::to_string(windowsOpened.size()));
        fields.emplace_back("clock_ms", "Capture clock (ms)", "Deterministic fixture clock", std::to_string(now));
        fields.emplace_back("window_state", "Window state", "Accepted close and deferred deletion", phaseName(window.phase));
        fields.emplace_back("windowTitle", "Window title", "QWidget::setWindowTitle", windows ? "RW ECRAM" : "RW IOPort", shown);
        fields.emplace_back("form_size", "Form size", "QWidget::resize", "1387 x 811");
        fields.emplace_back("browser_font", "Grid font family", "QFont::setFamily", windows ? "Courier New" : "Courier 10 Pitch");
        fields.emplace_back("font_points", "Point size of the eight controls", windows ? "No local size override" : "QFont::setPointSize",
                            windows ? "inherited" : "8");
        fields.emplace_back("scrollbar_policies", "Vertical and horizontal scrollbars", "2,2", "Always on");
        fields.emplace_back("first_value_armed", "First-value flag at opening", "1", "true");
        for (const auto &child : children)
            fields.emplace_back(child.name, child.label, child.raw, child.edited ? window.*child.edited : child.text, shown);
        if (shown) {
            result.panelTextEdits.emplace_back("lineEdit_3", "Bank Hex", window.bank);
            result.panelTextEdits.emplace_back("lineEdit", "Offset Hex", window.offset);
            result.panelTextEdits.emplace_back("lineEdit_2", "Value Hex", window.value);
        }
        fields.emplace_back("timer_interval_ms", "Repeating coarse timer (ms)", "QTimer::start", std::to_string(periodMs));
        fields.emplace_back("timer_parent", "Timer parent at construction", "QTimer", windows ? "unparented" : "viewer");
        fields.emplace_back("timer_active", "Timer connected and active", "timeout() -> refreshit()", truth(window.phase != Phase::Destroyed));
        fields.emplace_back("timer_callbacks", "Refresh callbacks", "refreshit() entry", std::to_string(window.callbacks));
        fields.emplace_back("last_timeout_ms", "Last refresh (ms)", "Fixture clock",
                            window.callbacks == 0 ? "" : std::to_string(window.lastTimeout));
        fields.emplace_back("reader_state", "Reader state", windows ? "Embedded QThread" : "No reader in this path", readerName(window.reader));
        if (windows) {
            fields.emplace_back("reader_priority", "Reader start priority", "QThread::start", "7");
            fields.emplace_back("reader_run", "Process reader run flag", run ? "1" : "0", truth(run));
            fields.emplace_back("reader_complete", "Process reader completion flag", complete ? "1" : "0", truth(complete));
        }
        fields.emplace_back("lifecycle_trace", "Window events in capture order", "Window number and event", trace);
        result.detail = "The fixture clock routes each timer to its own viewer. Refresh stops at the grid callback. "
                        "The Write button is shown as a caption.";
    }
};

void keys(const Json &object, std::initializer_list<const char *> allowed) {
    check(object.kind == Json::Object, "Expected an RW ECRAM viewer capture object");
    for (const auto &item : object.members)
        check(std::find(allowed.begin(), allowed.end(), item.first) != allowed.end(), "Unknown RW ECRAM viewer input");
}

EcramViewerEvent parseEvent(const Json &row) {
    const auto &op = row.at("op");
    check(op.kind == Json::String, "Expected a named viewer operation");
    EcramViewerEvent event{Operation::Open, 0, 0, {}};
    if (op.text == "open") keys(row, {"op"});
    else if (op.text == "advance") {
        keys(row, {"op", "to_ms"});
        event.operation = Operation::Advance;
        event.toMs = capture_json::uint(row.at("to_ms"), maxClockMs);
    } else {
        event.window = capture_json::uint(row.at("window"), maxWindows);
        if (op.text == "edit") {
            keys(row, {"op", "window", "fields"});
            event.operation = Operation::Edit;
            const auto &edits = row.at("fields");
            keys(edits, {"lineEdit_3", "lineEdit", "lineEdit_2"});
            for (const auto &item : edits.members) {
                check(item.second.kind == Json::String, "Expected captured QLineEdit text");
                event.fields.emplace(item.first, item.second.text);
            }
        } else {
            keys(row, {"op", "window"});
            if (op.text == "close") event.operation = Operation::Close;
            else if (op.text == "delete") event.operation = Operation::Delete;
            else if (op.text == "other-timer") event.operation = Operation::OtherTimer;
            else throw std::invalid_argument("Unknown RW ECRAM viewer operation");
        }
    }
    return event;
}
}

void replayEcramViewerLifecycle(EcramViewerEdition edition, const std::vector<EcramViewerEvent> &events,
                                unsigned viewWindow, BoardPanelResult &result, const Edits *overrides) {
    check(!events.empty() && events.size() <= maxEvents, "Expected 1 to 128 RW ECRAM viewer events");
    Lifecycle session(edition);
    for (const auto &event : events) session.apply(event);
    BoardPanelResult view;
    session.publish(viewWindow, view, overrides);
    result.panel.swap(view.panel);
    result.detail.swap(view.detail);
    result.fields.swap(view.fields);
    result.panelTextEdits.swap(view.panelTextEdits);
    result.error = 0;
}

void decodeR7Wrx90D(const Json &input, BoardPanelResult &result, const Edits *overrides) {
    check(result.action == "ecram-viewer-lifecycle", "Expected the RW ECRAM viewer lifecycle action");
    keys(input, {"original_os", "view_window", "events"});
    const auto &os = input.at("original_os");
    const bool windows = capture_json::equals(os, Json::String, "windows");
    check(windows || capture_json::equals(os, Json::String, "linux"), "Expected the Linux or Windows RW ECRAM viewer");
    const auto &rows = input.at("events");
    check(rows.kind == Json::Array && !rows.items.empty() && rows.items.size() <= maxEvents, "Expected 1 to 128 RW ECRAM viewer events");
    std::vector<EcramViewerEvent> events;
    events.reserve(rows.items.size());
    for (const auto &row : rows.items) events.push_back(parseEvent(row));
    replayEcramViewerLifecycle(windows ? EcramViewerEdition::Windows : EcramViewerEdition::Linux,
                              events, capture_json::uint(input.at("view_window"), maxWindows), result, overrides);
}
} }
