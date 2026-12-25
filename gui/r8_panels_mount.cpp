// SPDX-License-Identifier: GPL-2.0-only
#include "r8_panels_mount.h"
#include "r8_new_panels_widget.h"
#include "r8_unported_panels_widget.h"

#include <QLabel>
#include <QMainWindow>
#include <QTabWidget>
#include <QVBoxLayout>
#include <QWidget>

namespace octool { namespace gui {

QTabWidget *mountR8Panels(QMainWindow &window,
                          QTabWidget *tabs,
                          const std::shared_ptr<HardwareAccess> &access,
                          unsigned initialCpu) {
    (void)window;
    (void)access;
    (void)initialCpu;
    if (!tabs) return nullptr;

    auto *container = new QWidget(tabs);
    container->setObjectName(QStringLiteral("r8PanelsContainer"));
    auto *layout = new QVBoxLayout(container);

    auto *banner = new QLabel(
        QStringLiteral("R8 recovered motherboard, telemetry, and auxiliary panels. "
                       "Panels start detached when no dedicated EC/SMBus/serial transport "
                       "is bound; hardware writes remain explicitly gated."),
        container);
    banner->setObjectName(QStringLiteral("r8PanelsBanner"));
    banner->setWordWrap(true);
    layout->addWidget(banner);

    auto *r8Tabs = new QTabWidget(container);
    r8Tabs->setObjectName(QStringLiteral("r8PanelsTabs"));

    r8Tabs->addTab(new R8GptMbPanel(nullptr, nullptr, true, r8Tabs),
                   QStringLiteral("Strix Halo (gpt_mb)"));
    r8Tabs->addTab(new R8NvlMb3Panel(3, nullptr, nullptr, nullptr, nullptr, r8Tabs),
                   QStringLiteral("Nova Lake I2C (nvl_mb3)"));
    r8Tabs->addTab(new R8NvlMb3Panel(0, nullptr, nullptr, nullptr, nullptr, r8Tabs),
                   QStringLiteral("Nova Lake EC-SMB (nvl_mb3)"));
    r8Tabs->addTab(new R8NvlPressureChartWidget(nullptr, 100, 1000, false, r8Tabs),
                   QStringLiteral("Mount Compass (NVL 8-Zone)"));
    r8Tabs->addTab(new R8ArcMonitorWidget(nullptr, r8Tabs),
                   QStringLiteral("ARC Monitor"));
    r8Tabs->addTab(new R8CryoCoolerWidget(nullptr, core::R8CryoCrcMode::SafeUnsigned, false, r8Tabs),
                   QStringLiteral("Cryo Cooler"));
    r8Tabs->addTab(new R8DramRgbWidget(nullptr, nullptr,
                                       core::R8DramRgbPreambleMode::SafeControllerAddress, r8Tabs),
                   QStringLiteral("DRAM RGB"));
    r8Tabs->addTab(new R8SerialMonWidget(nullptr, r8Tabs),
                   QStringLiteral("Serial Monitor"));
    r8Tabs->addTab(new R8WheaMonitorWidget(nullptr, r8Tabs),
                   QStringLiteral("WHEA Monitor"));
    r8Tabs->addTab(new R8ForceSensorCompatWidget(nullptr, core::R8ForceSensorEdition::LegacyLinuxElf, r8Tabs),
                   QStringLiteral("Force Sensor (4-Zone)"));
    r8Tabs->addTab(new R8Am5TunersWidget(nullptr, nullptr, r8Tabs),
                   QStringLiteral("AM5 Tuners"));
    r8Tabs->addTab(new R8Am5VrmModuleWidget(nullptr, nullptr, core::r8Am5VrmVCore0Config(), r8Tabs),
                   QStringLiteral("TR5 VCore0 VRM"));
    r8Tabs->addTab(new R8Am5VrmModuleWidget(nullptr, nullptr, core::r8Am5VrmVCore1Config(), r8Tabs),
                   QStringLiteral("TR5 VCore1 VRM"));

    layout->addWidget(r8Tabs);
    tabs->addTab(container, QStringLiteral("R8 Panels"));
    return r8Tabs;
}

} }
