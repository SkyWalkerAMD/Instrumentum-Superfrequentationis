// SPDX-License-Identifier: GPL-2.0-only
#pragma once

class QMainWindow;
class QMenuBar;
class QTabWidget;
class QWidget;

namespace octool { namespace gui {

// Installs the original-style top QMenuBar ("Board Functions", "CPU",
// "Intel", "DB Query", "Others") on `window`. Every action switches directly
// to its corresponding Tab 0..10 and R8/R9 sub-tab panel with ZERO modal
// dialogs and ZERO startup hardware I/O. Idempotent if called repeatedly.
QMenuBar *installR9MainWindowMenus(QMainWindow &window,
                                   QTabWidget *topTabs,
                                   QWidget *r8LivePage,
                                   QTabWidget *r8LiveTabs,
                                   QWidget *r9SuitePage,
                                   QTabWidget *r9SuiteTabs);

} } // namespace octool::gui
