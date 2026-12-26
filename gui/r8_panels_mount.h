// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <memory>

class HardwareAccess;
class QMainWindow;
class QMenuBar;
class QTabWidget;

namespace octool { namespace gui {

struct R9MountedTabs {
    QTabWidget *r8LiveTabs = nullptr;
    QTabWidget *r9SuiteTabs = nullptr;
    QMenuBar *menuBar = nullptr;
};

// Mounts ALL 13 R9 domains (27 parity panels) onto `tabs` while preserving
// legacy MainWindow tab indices 0..8 untouched:
//   - Tab 9 ("R8 Live Panels"): D01 (9 panels) + D02 (4 panels) = 13 panels
//   - Tab 10 ("R9 Full Suite"): D03..D13 (14 panels)
// Also installs the top QMenuBar ("Board Functions", "CPU", "Intel",
// "DB Query", "Others"). All panels construct with ZERO hardware I/O, ZERO
// open()/ioctl()/dlopen() syscalls, ZERO active polling timers, and ZERO
// modal popups.
R9MountedTabs mountR9Panels(QMainWindow &window,
                            QTabWidget *tabs,
                            const std::shared_ptr<HardwareAccess> &access,
                            unsigned initialCpu,
                            bool suppressDialogs = false);

// Backward-compatible entrypoint called by gui/main.cpp; delegates to
// mountR9Panels() and returns the Tab 9 ("R8 Live Panels") inner QTabWidget.
QTabWidget *mountR8Panels(QMainWindow &window,
                          QTabWidget *tabs,
                          const std::shared_ptr<HardwareAccess> &access,
                          unsigned initialCpu);

} } // namespace octool::gui
