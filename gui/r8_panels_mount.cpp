// SPDX-License-Identifier: GPL-2.0-only
#include "r8_panels_mount.h"
#include "r9_common_ui.h"
#include "r9_d01_live_panels_widget.h"
#include "r9_d02_os_panels_widget.h"
#include "r9_d03_rw_debug_widget.h"
#include "r9_d04_board_vrm_widget.h"
#include "r9_d05_board_eng_widget.h"
#include "r9_d06_amd_oc_widget.h"
#include "r9_d07_intel_ctl_widget.h"
#include "r9_d08_xoc_pm_widget.h"
#include "r9_d09_octvb_vf_widget.h"
#include "r9_d10_ddr5_mem_widget.h"
#include "r9_d11_ui_util_widget.h"
#include "r9_d12_db_bt_widget.h"
#include "r9_d13_i3c_widget.h"
#include "r9_mainwindow_menus.h"

#include <QLabel>
#include <QMainWindow>
#include <QTabWidget>
#include <QVBoxLayout>
#include <QWidget>

namespace octool { namespace gui {

R9MountedTabs mountR9Panels(QMainWindow &window,
                            QTabWidget *tabs,
                            const std::shared_ptr<HardwareAccess> &access,
                            unsigned initialCpu,
                            bool suppressDialogs) {
    R9MountedTabs mounted;
    if (!tabs) return mounted;

    // Build shared live transport context with ZERO hardware/OS-device I/O
    // during construction; transports open lazily on explicit user actions.
    const R9PanelLiveContext ctx = makeR9PanelLiveContext(access, initialCpu, suppressDialogs);

    // ------------------------------------------------------------------------
    // Tab 9: R8 Live Panels (D01 9 board/sensor panels + D02 4 OS-device panels)
    // ------------------------------------------------------------------------
    auto *r8Container = new QWidget(tabs);
    r8Container->setObjectName(QStringLiteral("r8PanelsContainer"));
    auto *r8Layout = new QVBoxLayout(r8Container);

    auto *r8Banner = new QLabel(
        QStringLiteral("R8 live-wired motherboard, sensor, RGB, and OS-device panels "
                       "(D01–D02, 13 panels). All polling timers start stopped and every "
                       "hardware write remains explicitly confirmation-gated."),
        r8Container);
    r8Banner->setObjectName(QStringLiteral("r8PanelsBanner"));
    r8Banner->setWordWrap(true);
    r8Layout->addWidget(r8Banner);

    auto *r8Tabs = new QTabWidget(r8Container);
    r8Tabs->setObjectName(QStringLiteral("r8PanelsTabs"));
    addR9D01Tabs(r8Tabs, ctx);
    addR9D02Tabs(r8Tabs, ctx);
    r8Layout->addWidget(r8Tabs);
    tabs->addTab(r8Container, QStringLiteral("R8 Live Panels"));

    // ------------------------------------------------------------------------
    // Tab 10: R9 Full Suite (D03..D13, 14 interactive workbenches)
    // ------------------------------------------------------------------------
    auto *r9Container = new QWidget(tabs);
    r9Container->setObjectName(QStringLiteral("r9FullSuiteContainer"));
    auto *r9Layout = new QVBoxLayout(r9Container);

    auto *r9Banner = new QLabel(
        QStringLiteral("R9 full recovered workbench suite (D03–D13, 14 panels covering "
                       "RW Debug, VRM/Fan/Clamp, Bus Engineering, AMD OC, Intel Controls, "
                       "XOC/PM, OCTVB/VF, DDR5, UI/Affinity, DB/BT, and I3C). Live SPI EC "
                       "flashing stays hard-blocked; all writes require explicit confirmation."),
        r9Container);
    r9Banner->setObjectName(QStringLiteral("r9FullSuiteBanner"));
    r9Banner->setWordWrap(true);
    r9Layout->addWidget(r9Banner);

    auto *r9Tabs = new QTabWidget(r9Container);
    r9Tabs->setObjectName(QStringLiteral("r9FullSuiteTabs"));

    r9Tabs->addTab(new R9D03RwDebugPanel(ctx, r9Tabs), QStringLiteral("RW Debug (D03)"));
    addR9D04Tabs(r9Tabs, ctx);
    addR9D05Tabs(r9Tabs, ctx);
    r9Tabs->addTab(new R9D06AmdOcPanel(ctx, r9Tabs), QStringLiteral("AMD OC Suite (D06)"));
    r9Tabs->addTab(new R9D07IntelCtlPanel(ctx, r9Tabs), QStringLiteral("Intel Controls (D07)"));
    addR9D08Tab(r9Tabs, ctx);
    r9Tabs->addTab(new R9D09OctvbVfPanel(ctx, r9Tabs), QStringLiteral("Intel OCTVB & V/F (D09)"));
    r9Tabs->addTab(new R9D10Ddr5MemPanel(ctx, r9Tabs), QStringLiteral("DDR5 Memory (D10)"));
    r9Tabs->addTab(new R9D11UiUtilPanel(ctx, r9Tabs), QStringLiteral("UI & Utility (D11)"));
    addR9D12Tabs(r9Tabs, ctx);
    addR9D13Tabs(r9Tabs, ctx);

    r9Layout->addWidget(r9Tabs);
    tabs->addTab(r9Container, QStringLiteral("R9 Full Suite"));

    mounted.r8LiveTabs = r8Tabs;
    mounted.r9SuiteTabs = r9Tabs;
    mounted.menuBar = installR9MainWindowMenus(window, tabs, r8Container, r8Tabs,
                                               r9Container, r9Tabs);
    return mounted;
}

QTabWidget *mountR8Panels(QMainWindow &window,
                          QTabWidget *tabs,
                          const std::shared_ptr<HardwareAccess> &access,
                          unsigned initialCpu) {
    return mountR9Panels(window, tabs, access, initialCpu, false).r8LiveTabs;
}

} } // namespace octool::gui
