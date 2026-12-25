// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <memory>

class HardwareAccess;
class QMainWindow;
class QTabWidget;

namespace octool { namespace gui {

// Mounts the recovered R8 panel collection as a dedicated tab appended after
// the existing MainWindow tabs (indices 0..8 stay unchanged). All panels start
// in offline/detached safe mode with zero background polling threads or modal
// popups during window construction.
QTabWidget *mountR8Panels(QMainWindow &window,
                          QTabWidget *tabs,
                          const std::shared_ptr<HardwareAccess> &access,
                          unsigned initialCpu);

} }
