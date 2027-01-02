// SPDX-License-Identifier: GPL-2.0-only
#include "registerpanel.h"
#include "pstates.h"
#include "platformpanels.h"
#include "amdpmpanel.h"
#include "authorizationpanel.h"
#include "platform/system_info.h"
#include <QApplication>
#include <QCoreApplication>
#include <QJsonArray>
#include "umcpanel.h"
#include "r8_panels_mount.h"
#include "intelocpanel.h"
#include "intelvfpanel.h"
#include "intelturbopanel.h"
#include "inteluncorepanel.h"
#include "intelmemorypanel.h"
#include "intelclockpanel.h"
#include "inteltvbpanel.h"
#include "inteltvbtablepanel.h"
#include "intelenergypanel.h"
#include "inteliccmaxpanel.h"
#include "intelavxpanel.h"
#include "intelbclkvoltagepanel.h"
#include "intelthermalpanel.h"
#include "intellimitspanel.h"
#include <QJsonDocument>
#include <QJsonObject>
#include <QFormLayout>
#include <QLabel>
#include <QMainWindow>
#include <QPixmap>
#include <QSysInfo>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <cstring>
#include <iostream>

static int diagnostics(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const auto info = octool::platform::systemInfo();
    QJsonArray allowed;
    for (auto cpu : info.allowedCpus) allowed.append(int(cpu));
    const QJsonObject report{{"version", OCTOOL_VERSION}, {"os", QSysInfo::prettyProductName()},
        {"kernel", QSysInfo::kernelVersion()}, {"architecture", QSysInfo::currentCpuArchitecture()},
        {"cpu_model", QString::fromStdString(info.cpuModel)}, {"online_cpus", double(info.onlineCpus)},
        {"allowed_cpus", allowed}, {"affinity_error", info.affinityError},
        {"module_loaded", info.moduleLoaded}, {"helper_installed", info.helperInstalled},
        {"register_access_tested", false}};
    std::cout << QJsonDocument(report).toJson().constData();
    return info.affinityError ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && std::strcmp(argv[1], "--diagnose") == 0) return diagnostics(argc, argv);
    QApplication app(argc, argv);
    app.setApplicationName("octool");
    app.setOrganizationName("OCTool");
    app.setApplicationVersion(OCTOOL_VERSION);
    auto access = std::make_shared<HardwareAccess>();
    const auto info = octool::platform::systemInfo();
    const unsigned initialCpu = info.allowedCpus.empty() ? 0 : info.allowedCpus.front();
    QMainWindow window;
    window.setObjectName("MainWindow");
    window.setWindowTitle("OCTool — Platform controls and hardware information");
    window.resize(1100, 760);
    auto *tabs = new QTabWidget(&window);
    auto *overview = new QWidget(tabs);
    auto *layout = new QVBoxLayout(overview);
    auto *heading = new QLabel("Instrumentum Superfrequentationis", overview);
    QFont title = heading->font(); title.setPointSize(18); title.setBold(true); heading->setFont(title);
    layout->addWidget(heading);
    auto *form = new QFormLayout;
    auto row = [form, overview](const QString &label, const QString &value) {
        auto *text = new QLabel(value, overview); text->setWordWrap(true);
        text->setTextInteractionFlags(Qt::TextSelectableByMouse); form->addRow(label, text);
    };
    row("CPU", info.cpuModel.empty() ? "Unavailable" : QString::fromStdString(info.cpuModel));
    row("Online logical CPUs", info.onlineCpus > 0 ? QString::number(info.onlineCpus) : "Unavailable");
    row("CPUs available to this process", info.affinityError ? "Unavailable" : QString::number(info.allowedCpus.size()));
    row("Operating system", QSysInfo::prettyProductName());
    row("Kernel", QSysInfo::kernelVersion());
    row("Architecture", QSysInfo::currentCpuArchitecture());
    row("OCTool", app.applicationVersion());
    layout->addLayout(form);
    layout->addWidget(new AuthorizationPanel(access, overview));
    auto *scope = new QLabel("Full 13-domain GUI and CLI suite (27 recovered panels across Tab 0-8 core platform controls, "
        "R8 Live Panels D01-D02, and R9 Full Suite D03-D13): raw MSR / MMIO / PCI / EC / mailbox debug, "
        "AMD PStates / SMU / PBO / UMC / AM5 & TR5 tuning, Intel power / OC / XOC / PM / OCTVB / V-F controls, "
        "DDR5 SPD / PMIC / timing / RGB tools, VRM / fan / bus engineering, and OS-device monitors. "
        "All panels open with zero startup hardware I/O, require explicit write confirmation, and keep live SPI EC flashing hard-blocked.", overview);
    scope->setWordWrap(true); layout->addWidget(scope);
    layout->addStretch();
    tabs->addTab(overview, "Information");
    tabs->addTab(new RegisterPanel(Space::Msr, access, tabs, initialCpu), "MSR");
    tabs->addTab(new RegisterPanel(Space::Memory, access, tabs), "MMIO");
    tabs->addTab(new RegisterPanel(Space::Pci, access, tabs), "PCI");
    tabs->addTab(new PstatesPanel(access, tabs, initialCpu), "AMD PStates");
    auto *intel = new QTabWidget(tabs);
    intel->addTab(new IntelControlsPanel(access, intel, initialCpu), "Power / performance");
    intel->addTab(new IntelOcPanel(access, intel, initialCpu), "Core / cache voltage and ratio");
    intel->addTab(new IntelVfPanel(access, intel, initialCpu), "V/F points");
    intel->addTab(new IntelTurboPanel(access, intel, initialCpu), "Turbo ratio groups");
    intel->addTab(new IntelUncorePanel(access, intel, initialCpu), "Ring / LLC range");
    intel->addTab(new IntelMemoryPanel(access, intel, initialCpu), "Memory timings");
    intel->addTab(new IntelClockPanel(access, intel, initialCpu), "Clock information");
    intel->addTab(new IntelTvbPanel(access, intel, initialCpu), "TVB && Ring DownBin");
    intel->addTab(new IntelTvbTablePanel(access, intel, initialCpu), "TVB thresholds");
    intel->addTab(new IntelEnergyPanel(access, intel, initialCpu), "Energy optimization");
    intel->addTab(new IntelBclkVoltagePanel(access, intel, initialCpu), "BCLK voltage");
    intel->addTab(new IntelIccMaxPanel(access, intel, initialCpu), "IA current limit");
    intel->addTab(new IntelAvxPanel(access, intel, initialCpu), "AVX2 offset");
    intel->addTab(new IntelThermalPanel(access, intel, initialCpu), "Thermal limit");
    intel->addTab(new IntelLimitsPanel(access, intel, initialCpu), "Limit reasons");
    tabs->addTab(intel, "Intel Controls");
    auto *amd = new QTabWidget(tabs);
    amd->addTab(new AmdTuningPanel(access, amd, initialCpu), "SMU / curves");
    amd->addTab(new AmdPmPanel(amd, octool::core::AmdPmReader(), access, initialCpu), "PM telemetry");
    tabs->addTab(amd, "AMD tuning");
    tabs->addTab(new MemoryBoardPanel(tabs), "Memory / Motherboard");
    tabs->addTab(new UmcPanel(access,tabs,initialCpu), "AMD UMC");
    octool::gui::mountR8Panels(window, tabs, access, initialCpu);
    window.setCentralWidget(tabs);
    window.show();
    // CI requests snapshots of these real windows for visual inspection.
    // Normal launches have no screenshot path and create no image files.
    const QString capture = qEnvironmentVariable("OCTOOL_SMOKE_SCREENSHOT");
    if (!capture.isEmpty()) QTimer::singleShot(1000, &window, [&window, tabs, intel, amd, capture] {
        for (int page = 0; page < tabs->count(); ++page) {
            tabs->setCurrentIndex(page);
            window.grab().save(capture + QString("-%1.png").arg(page));
            if (page == 5) {
                intel->setCurrentIndex(1);
                window.grab().save(capture + "-5-voltage.png");
                intel->setCurrentIndex(2);
                window.grab().save(capture + "-5-vf.png");
                intel->setCurrentIndex(3);
                window.grab().save(capture + "-5-turbo.png");
                intel->setCurrentIndex(4);
                window.grab().save(capture + "-5-uncore.png");
                intel->setCurrentIndex(5);
                window.grab().save(capture + "-5-memory.png");
                intel->setCurrentIndex(6);
                window.grab().save(capture + "-5-clock.png");
                intel->setCurrentIndex(7);
                window.grab().save(capture + "-5-tvb.png");
                intel->setCurrentIndex(8);
                window.grab().save(capture + "-5-tvb-table.png");
                intel->setCurrentIndex(9);
                window.grab().save(capture + "-5-energy.png");
                intel->setCurrentIndex(11);
                window.grab().save(capture + "-5-iccmax.png");
                intel->setCurrentIndex(0);
            }
            if (page == 6) {
                amd->setCurrentIndex(1);
                window.grab().save(capture + "-6-pm.png");
                amd->setCurrentIndex(0);
            }
        }
        tabs->setCurrentIndex(0);
    });
    return app.exec();
}
