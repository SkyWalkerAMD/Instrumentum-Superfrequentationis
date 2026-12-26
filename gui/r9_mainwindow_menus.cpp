// SPDX-License-Identifier: GPL-2.0-only
#include "r9_mainwindow_menus.h"

#include <QAction>
#include <QMainWindow>
#include <QMenu>
#include <QMenuBar>
#include <QObject>
#include <QString>
#include <QTabWidget>
#include <QWidget>

namespace octool { namespace gui {

namespace {

void switchToTopTab(QTabWidget *topTabs, int topIndex) {
    if (!topTabs) return;
    if (topIndex >= 0 && topIndex < topTabs->count()) {
        topTabs->setCurrentIndex(topIndex);
    }
}

void switchToSubPanel(QTabWidget *topTabs,
                      QWidget *topPage,
                      QTabWidget *subTabs,
                      const QString &panelObjectName) {
    if (!topTabs) return;
    if (topPage) {
        const int pageIdx = topTabs->indexOf(topPage);
        if (pageIdx >= 0) {
            topTabs->setCurrentIndex(pageIdx);
        }
    }
    if (!subTabs || panelObjectName.isEmpty()) return;
    for (int i = 0; i < subTabs->count(); ++i) {
        QWidget *page = subTabs->widget(i);
        if (!page) continue;
        if (page->objectName() == panelObjectName ||
            page->findChild<QWidget *>(panelObjectName) != nullptr) {
            subTabs->setCurrentIndex(i);
            return;
        }
    }
}

QAction *addTopTabAction(QMenu *menu,
                         const char *objectName,
                         const char *label,
                         QTabWidget *topTabs,
                         int topIndex) {
    QAction *action = menu->addAction(QString::fromLatin1(label));
    action->setObjectName(QString::fromLatin1(objectName));
    QObject::connect(action, &QAction::triggered, topTabs, [topTabs, topIndex]() {
        switchToTopTab(topTabs, topIndex);
    });
    return action;
}

QAction *addSubPanelAction(QMenu *menu,
                           const char *objectName,
                           const char *label,
                           QTabWidget *topTabs,
                           QWidget *topPage,
                           QTabWidget *subTabs,
                           const char *panelObjectName) {
    QAction *action = menu->addAction(QString::fromLatin1(label));
    action->setObjectName(QString::fromLatin1(objectName));
    const QString targetName = QString::fromLatin1(panelObjectName);
    QObject::connect(action, &QAction::triggered, topTabs,
                     [topTabs, topPage, subTabs, targetName]() {
                         switchToSubPanel(topTabs, topPage, subTabs, targetName);
                     });
    return action;
}

} // namespace

QMenuBar *installR9MainWindowMenus(QMainWindow &window,
                                   QTabWidget *topTabs,
                                   QWidget *r8LivePage,
                                   QTabWidget *r8LiveTabs,
                                   QWidget *r9SuitePage,
                                   QTabWidget *r9SuiteTabs) {
    QMenuBar *bar = window.menuBar();
    if (!bar || !topTabs) return bar;

    bar->setObjectName(QStringLiteral("r9MainWindowMenuBar"));
    if (bar->findChild<QMenu *>(QStringLiteral("r9MenuBoardFunctions")) != nullptr) {
        return bar;
    }

    // 1. Board Functions (Legacy Tab 7 + D01 Board/Sensor + D04 VRM + D05 Eng/FlashEC + D13 I3C)
    QMenu *boardMenu = bar->addMenu(QStringLiteral("Board Functions"));
    boardMenu->setObjectName(QStringLiteral("r9MenuBoardFunctions"));
    addTopTabAction(boardMenu, "r9ActLegacyMemoryBoard",
                    "Memory / Motherboard (Tab 7)", topTabs, 7);
    boardMenu->addSeparator();
    addSubPanelAction(boardMenu, "r9ActD01GptMb", "Strix Halo Motherboard (gpt_mb)",
                      topTabs, r8LivePage, r8LiveTabs, "r9D01GptMbPanel");
    addSubPanelAction(boardMenu, "r9ActD01NvlMb3I2c", "Nova Lake I2C (nvl_mb3)",
                      topTabs, r8LivePage, r8LiveTabs, "r9D01NvlMb3I2cPanel");
    addSubPanelAction(boardMenu, "r9ActD01NvlMb3EcSmb", "Nova Lake EC-SMB (nvl_mb3)",
                      topTabs, r8LivePage, r8LiveTabs, "r9D01NvlMb3EcSmbPanel");
    addSubPanelAction(boardMenu, "r9ActD01MountCompass", "Mount Compass (8-Zone Pressure)",
                      topTabs, r8LivePage, r8LiveTabs, "r9D01MountCompassPanel");
    addSubPanelAction(boardMenu, "r9ActD01ForceSensor", "Force Sensor (4-Zone Legacy)",
                      topTabs, r8LivePage, r8LiveTabs, "r9D01ForceSensorPanel");
    addSubPanelAction(boardMenu, "r9ActD01DramRgb", "ENE Aura DRAM RGB (dimm_rgb)",
                      topTabs, r8LivePage, r8LiveTabs, "r9D01DramRgbPanel");
    addSubPanelAction(boardMenu, "r9ActD01Am5Tuners", "AM5 / TRX50 Tuners",
                      topTabs, r8LivePage, r8LiveTabs, "r9D01Am5TunersPanel");
    addSubPanelAction(boardMenu, "r9ActD01Tr5Vrm0", "TR5 VCore0 VRM (0x84)",
                      topTabs, r8LivePage, r8LiveTabs, "r9D01Tr5Vrm0Panel");
    addSubPanelAction(boardMenu, "r9ActD01Tr5Vrm1", "TR5 VCore1 VRM (0x90)",
                      topTabs, r8LivePage, r8LiveTabs, "r9D01Tr5Vrm1Panel");
    boardMenu->addSeparator();
    addSubPanelAction(boardMenu, "r9ActD04VrmMonitor", "Raw VRM Monitor (Read-Only)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D04VrmMonitorPanel");
    addSubPanelAction(boardMenu, "r9ActD04BoardVrmTuning", "ASUS VRM / VClamp / DOS / Fan",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D04BoardVrmTuningPanel");
    addSubPanelAction(boardMenu, "r9ActD05BoardEng", "Bus Engineering (SIO/PECI/SB-RMI/OSC)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D05BoardEngPanel");
    addSubPanelAction(boardMenu, "r9ActD05FlashEc", "Flash EC (Offline Inspect Only)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D05FlashEcPanel");
    addSubPanelAction(boardMenu, "r9ActD13I3cSuite", "I3C Master / Slave Suite",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D13I3cSuitePanel");

    // 2. CPU (Legacy Tabs 0, 4, 6, 8 + D06 AMD OC + D10 DDR5 Memory)
    QMenu *cpuMenu = bar->addMenu(QStringLiteral("CPU"));
    cpuMenu->setObjectName(QStringLiteral("r9MenuCpu"));
    addTopTabAction(cpuMenu, "r9ActLegacyInfo", "Information (Tab 0)", topTabs, 0);
    addTopTabAction(cpuMenu, "r9ActLegacyAmdPstates", "AMD PStates (Tab 4)", topTabs, 4);
    addTopTabAction(cpuMenu, "r9ActLegacyAmdTuning", "AMD Tuning / PM (Tab 6)", topTabs, 6);
    addTopTabAction(cpuMenu, "r9ActLegacyAmdUmc", "AMD UMC (Tab 8)", topTabs, 8);
    cpuMenu->addSeparator();
    addSubPanelAction(cpuMenu, "r9ActD06AmdOc", "AMD OC Suite (R9 D06)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D06AmdOcPanel");
    addSubPanelAction(cpuMenu, "r9ActD10Ddr5Mem", "DDR5 Memory Suite (R9 D10)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D10Ddr5MemPanel");

    // 3. Intel (Legacy Tab 5 + D07 Intel Controls + D08 XOC & PM + D09 OCTVB & V/F + D02 ARC/Cryo)
    QMenu *intelMenu = bar->addMenu(QStringLiteral("Intel"));
    intelMenu->setObjectName(QStringLiteral("r9MenuIntel"));
    addTopTabAction(intelMenu, "r9ActLegacyIntelControls",
                    "Intel Controls (Tab 5)", topTabs, 5);
    intelMenu->addSeparator();
    addSubPanelAction(intelMenu, "r9ActD07IntelCtl", "Intel Controls Suite (R9 D07)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D07IntelCtlPanel");
    addSubPanelAction(intelMenu, "r9ActD08XocPmTools", "Intel XOC & Live PM (R9 D08)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D08XocPmToolsPanel");
    addSubPanelAction(intelMenu, "r9ActD09OctvbVf", "Intel OCTVB & V/F Curve (R9 D09)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D09OctvbVfPanel");
    intelMenu->addSeparator();
    addSubPanelAction(intelMenu, "r9ActD02ArcMonitor", "Intel ARC GPU Monitor",
                      topTabs, r8LivePage, r8LiveTabs, "r9D02ArcMonitorPanel");
    addSubPanelAction(intelMenu, "r9ActD02CryoCooler", "Intel Cryo Cooler",
                      topTabs, r8LivePage, r8LiveTabs, "r9D02CryoCoolerPanel");

    // 4. DB Query (D12 Predictive DB Models + Bluetooth Remote Telemetry)
    QMenu *dbMenu = bar->addMenu(QStringLiteral("DB Query"));
    dbMenu->setObjectName(QStringLiteral("r9MenuDbQuery"));
    addSubPanelAction(dbMenu, "r9ActD12DbQuery", "Predictive DB Query Suite (R9 D12)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D12DbQueryPanel");
    addSubPanelAction(dbMenu, "r9ActD12BtRemote", "Bluetooth Remote Telemetry (R9 D12)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D12BtRemotePanel");

    // 5. Others (Legacy Tabs 1..3 + D03 RW Debug + D02 Serial/WHEA + D11 UI/Affinity)
    QMenu *othersMenu = bar->addMenu(QStringLiteral("Others"));
    othersMenu->setObjectName(QStringLiteral("r9MenuOthers"));
    addTopTabAction(othersMenu, "r9ActLegacyMsr", "MSR Register Panel (Tab 1)", topTabs, 1);
    addTopTabAction(othersMenu, "r9ActLegacyMmio", "MMIO Register Panel (Tab 2)", topTabs, 2);
    addTopTabAction(othersMenu, "r9ActLegacyPci", "PCI Register Panel (Tab 3)", topTabs, 3);
    othersMenu->addSeparator();
    addSubPanelAction(othersMenu, "r9ActD03RwDebug", "Low-Level RW Debug Suite (R9 D03)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D03RwDebugPanel");
    addSubPanelAction(othersMenu, "r9ActD02SerialMonitor", "Serial Monitor & Slew Rate",
                      topTabs, r8LivePage, r8LiveTabs, "r9D02SerialMonitorPanel");
    addSubPanelAction(othersMenu, "r9ActD02WheaMonitor", "WHEA / Linux MCE Monitor",
                      topTabs, r8LivePage, r8LiveTabs, "r9D02WheaMonitorPanel");
    addSubPanelAction(othersMenu, "r9ActD11UiUtil", "UI Plotters, Font & Affinity (R9 D11)",
                      topTabs, r9SuitePage, r9SuiteTabs, "r9D11UiUtilPanel");

    return bar;
}

} } // namespace octool::gui
