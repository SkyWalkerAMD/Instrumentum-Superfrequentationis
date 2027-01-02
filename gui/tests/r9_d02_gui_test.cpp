// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d02_os_panels_widget.h"
#include "core/r9_parity_catalog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTextBrowser>
#include <QTimer>
#include <QtTest/QtTest>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

class MockIgclBackend final : public R8IgclBackend {
public:
    std::uint32_t initCtlRc = 0u;
    int initErr = 0;
    std::vector<R8ArcAdapterInfo> adapters;
    R8ArcTelemetrySnapshot snap;
    unsigned initCalls = 0u;
    unsigned enumCalls = 0u;
    unsigned sampleCalls = 0u;
    unsigned closeCalls = 0u;

    int init(std::uint32_t &ctlResult) override {
        ++initCalls;
        ctlResult = initCtlRc;
        return initErr;
    }
    int enumerateAdapters(std::vector<R8ArcAdapterInfo> &out) override {
        ++enumCalls;
        out = adapters;
        return 0;
    }
    int setOverclockWaiver(std::uint32_t) override { return 0; }
    int readTelemetrySample(std::uint32_t, R8ArcTelemetrySnapshot &out) override {
        ++sampleCalls;
        out = snap;
        return 0;
    }
    void close() override { ++closeCalls; }
};

class MockCryoTransport final : public R8CryoTransport {
public:
    int openErr = 0;
    int exchangeErr = 0;
    std::map<std::uint8_t, std::uint32_t> replies;
    std::vector<std::uint8_t> sentCmds;
    std::vector<std::uint32_t> sentPayloads;
    std::string lastPort;
    unsigned openCalls = 0u;
    unsigned closeCalls = 0u;

    int openDevice(const std::string &port) override {
        ++openCalls;
        lastPort = port;
        return openErr;
    }
    int exchangeFrame(const std::uint8_t tx[8], std::uint8_t rx[8]) override {
        const std::uint8_t cmd = tx[1];
        const std::uint32_t txPayload =
            static_cast<std::uint32_t>(tx[2]) |
            (static_cast<std::uint32_t>(tx[3]) << 8) |
            (static_cast<std::uint32_t>(tx[4]) << 16) |
            (static_cast<std::uint32_t>(tx[5]) << 24);
        sentCmds.push_back(cmd);
        sentPayloads.push_back(txPayload);
        if (exchangeErr != 0) return exchangeErr;

        const std::uint32_t val = replies.count(cmd) ? replies[cmd] : 0u;
        rx[0] = 0xAAu;
        rx[1] = (cmd == 0x00u) ? 0x00u : static_cast<std::uint8_t>((cmd + 0x7Fu) & 0xFFu);
        rx[2] = static_cast<std::uint8_t>(val & 0xFFu);
        rx[3] = static_cast<std::uint8_t>((val >> 8) & 0xFFu);
        rx[4] = static_cast<std::uint8_t>((val >> 16) & 0xFFu);
        rx[5] = static_cast<std::uint8_t>((val >> 24) & 0xFFu);
        const std::uint16_t crc = r8CryoCrc16Ccitt(rx, 6);
        rx[6] = static_cast<std::uint8_t>(crc & 0xFFu);
        rx[7] = static_cast<std::uint8_t>((crc >> 8) & 0xFFu);
        return 0;
    }
    void closeDevice() override { ++closeCalls; }
};

class MockSerialTransport final : public R8SerialTransport {
public:
    std::vector<std::string> ports;
    std::vector<std::uint8_t> rx;
    std::vector<std::uint8_t> capture;
    std::vector<std::uint8_t> txLog;
    int writeErr = 0;
    unsigned enumCalls = 0u;
    unsigned openCalls = 0u;
    unsigned writeCalls = 0u;
    unsigned captureCalls = 0u;
    unsigned closeCalls = 0u;

    std::vector<std::string> enumeratePorts() override {
        ++enumCalls;
        return ports;
    }
    int openPort(const std::string &, std::uint32_t, std::uint32_t) override {
        ++openCalls;
        return 0;
    }
    int writeBytes(const std::uint8_t *data, std::size_t len) override {
        ++writeCalls;
        if (writeErr != 0) return writeErr;
        txLog.insert(txLog.end(), data, data + len);
        return 0;
    }
    int readAvailable(std::vector<std::uint8_t> &out) override {
        out = rx;
        rx.clear();
        return 0;
    }
    int captureBound(std::size_t, std::vector<std::uint8_t> &out) override {
        ++captureCalls;
        out = capture;
        return 0;
    }
    void closePort() override { ++closeCalls; }
};

class MockWheaSource final : public R8WheaLogSource {
public:
    std::vector<std::string> xmlLines;
    std::vector<std::string> mceLines;
    R8LinuxRasSummary rasSummary;
    bool enableRasSummary = false;
    unsigned fetchXmlCalls = 0u;
    unsigned fetchMceCalls = 0u;
    unsigned fetchRasCalls = 0u;

    int fetchEventXmlLines(std::vector<std::string> &linesOut) override {
        ++fetchXmlCalls;
        linesOut = xmlLines;
        return 0;
    }
    int resolveApicToThread(std::uint32_t apicId, int &threadIdOut) override {
        threadIdOut = static_cast<int>(apicId / 2u);
        return 0;
    }
    int resolvePidToName(std::uint32_t pid, std::string &nameOut) override {
        nameOut = "worker_" + std::to_string(pid);
        return 0;
    }
    int fetchLinuxMceFallback(std::vector<std::string> &mceLinesOut) override {
        ++fetchMceCalls;
        mceLinesOut = mceLines;
        return mceLines.empty() ? -ENOENT : 0;
    }
    int fetchLinuxRasSummary(R8LinuxRasSummary &summaryOut) override {
        ++fetchRasCalls;
        if (!enableRasSummary) {
            summaryOut = R8LinuxRasSummary();
            return -ENOENT;
        }
        summaryOut = rasSummary;
        return 0;
    }
};

// Builds a deterministic 3-wire SVI3 CSV sample train containing one valid Write packet
// (bit 2 = SVC clock, bit 0 = SVD data, bit 1 = SVT ack/telemetry):
// 0->1 Start bit, 8-bit Write Cmd (type=2), 8-bit reg, 8-bit data, 3-bit CRC, 2-bit Endpacket,
// followed by SVT Slave Ack + Completed Ack (1).
QString makeValidSviCsv(std::uint8_t regIdx, std::uint8_t dataVal, std::uint8_t crc3) {
    auto mirror = [](std::uint8_t v, int bits) -> std::uint8_t {
        unsigned out = 0u;
        unsigned cur = static_cast<unsigned>(v);
        for (int i = 0; i < bits; ++i) {
            out = (out << 1u) | (cur & 1u);
            cur >>= 1u;
        }
        return static_cast<std::uint8_t>(out & 0xFFu);
    };

    const std::uint8_t wireCmd = static_cast<std::uint8_t>(mirror(2u, 3) << 2u); // Write Cmd
    const std::uint8_t wireReg = mirror(regIdx, 8);
    const std::uint8_t wireData = mirror(dataVal, 8);
    const std::uint8_t wireCrc = mirror(crc3, 3);
    const std::uint8_t wireEnd = mirror(1u, 2);
    const std::uint8_t wireAck = mirror(1u, 2); // Completed Ack

    QString csv;
    auto pushClk = [&](int svd, int svt) {
        const int low = (svd & 1) | ((svt & 1) << 1);
        const int high = low | 4; // SVC = bit 2
        csv += QString::number(low) + QStringLiteral(",\n");
        csv += QString::number(high) + QStringLiteral(",\n");
    };

    pushClk(0, 1);
    pushClk(1, 1); // Start bit
    for (int i = 0; i < 8; ++i) pushClk((wireCmd >> i) & 1, 1);
    for (int i = 0; i < 8; ++i) pushClk((wireReg >> i) & 1, 1);
    for (int i = 0; i < 8; ++i) pushClk((wireData >> i) & 1, 1);
    for (int i = 0; i < 3; ++i) pushClk((wireCrc >> i) & 1, 1);
    for (int i = 0; i < 2; ++i) pushClk((wireEnd >> i) & 1, 1);
    pushClk(0, 0);
    pushClk(0, 0); // Slave Ack
    pushClk(0, wireAck & 1);
    pushClk(0, (wireAck >> 1) & 1);
    return csv;
}

bool writeTextFile(const QString &path, const QString &text) {
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    const QByteArray utf8 = text.toUtf8();
    const qint64 n = f.write(utf8);
    f.close();
    return n == utf8.size();
}

QString readTextFile(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return QString();
    return QString::fromUtf8(f.readAll());
}

} // namespace

class R9D02GuiTest : public QObject {
    Q_OBJECT
private slots:
    void testCatalogParityAndAddR9D02Tabs();
    void testArcMonitorHostLiveOfflineAndLifetime();
    void testCryoCoolerHostPortsTelemetryGatedWritesResetAndOffline();
    void testSerialMonitorHostPortsGatedSendRecordSviSlewAndExport();
    void testWheaMonitorHostLiveMceFallbackOfflineParseAndExport();
};

void R9D02GuiTest::testCatalogParityAndAddR9D02Tabs() {
    const std::vector<const R9ParityEntry *> d02 = listR9ParityByDomain("D02");
    QCOMPARE(d02.size(), static_cast<std::size_t>(4u));

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    auto igcl = std::make_shared<MockIgclBackend>();
    auto cryo = std::make_shared<MockCryoTransport>();
    auto serial = std::make_shared<MockSerialTransport>();
    auto whea = std::make_shared<MockWheaSource>();
    ctx.transports.igcl = igcl;
    ctx.transports.cryo = cryo;
    ctx.transports.serial = serial;
    ctx.transports.whea = whea;

    // Null tab widget safety
    addR9D02Tabs(nullptr, ctx);

    QTabWidget tabs;
    addR9D02Tabs(&tabs, ctx);
    QCOMPARE(tabs.count(), 4);

    // Every D02 catalog guiObjectName MUST exist verbatim in the tab widget.
    for (std::size_t i = 0; i < d02.size(); ++i) {
        const QString objName = QString::fromStdString(d02[i]->guiObjectName);
        QWidget *found = tabs.findChild<QWidget *>(objName);
        QVERIFY2(found != nullptr, qPrintable(objName));
        const R9ParityEntry *lookup = findR9ParityByGuiObject(found->objectName().toStdString());
        QVERIFY(lookup == d02[i]);
    }

    // Strict zero-I/O & zero-timer invariant in constructors!
    QCOMPARE(igcl->initCalls, 0u);
    QCOMPARE(igcl->enumCalls, 0u);
    QCOMPARE(igcl->sampleCalls, 0u);
    QCOMPARE(cryo->openCalls, 0u);
    QCOMPARE(cryo->sentCmds.size(), static_cast<std::size_t>(0u));
    QCOMPARE(serial->enumCalls, 0u);
    QCOMPARE(serial->openCalls, 0u);
    QCOMPARE(serial->writeCalls, 0u);
    QCOMPARE(whea->fetchXmlCalls, 0u);
    QCOMPARE(whea->fetchMceCalls, 0u);

    auto *arcHost = tabs.findChild<R9D02ArcMonitorHost *>(QStringLiteral("r9D02ArcMonitorPanel"));
    auto *cryoHost = tabs.findChild<R9D02CryoCoolerHost *>(QStringLiteral("r9D02CryoCoolerPanel"));
    auto *serHost = tabs.findChild<R9D02SerialMonitorHost *>(QStringLiteral("r9D02SerialMonitorPanel"));
    auto *wheaHost = tabs.findChild<R9D02WheaMonitorHost *>(QStringLiteral("r9D02WheaMonitorPanel"));
    QVERIFY(arcHost != nullptr && cryoHost != nullptr && serHost != nullptr && wheaHost != nullptr);
    QVERIFY(!arcHost->innerWidget()->refreshTimer()->isActive());
    QVERIFY(!cryoHost->innerWidget()->monitorTimer()->isActive());
    QVERIFY(!cryoHost->innerWidget()->heartbeatTimer()->isActive());
    QVERIFY(!serHost->innerWidget()->rxTimer()->isActive());
    QVERIFY(!serHost->innerWidget()->browseTimer()->isActive());
    QVERIFY(!wheaHost->innerWidget()->pollTimer()->isActive());
}

void R9D02GuiTest::testArcMonitorHostLiveOfflineAndLifetime() {
    // 1. IGCL load error 0x40000026 MUST NOT exit process
    {
        auto failIgcl = std::make_shared<MockIgclBackend>();
        failIgcl->initCtlRc = 0x40000026u;
        R9PanelLiveContext ctx;
        ctx.suppressDialogs = true;
        ctx.transports.igcl = failIgcl;

        R9D02ArcMonitorHost host(ctx);
        QCOMPARE(host.objectName(), QStringLiteral("r9D02ArcMonitorPanel"));
        QCOMPARE(failIgcl->initCalls, 0u);

        const R8ArcOpenResult openErr = host.openLive();
        QCOMPARE(openErr.error, -ENODEV);
        QVERIFY(openErr.processExitAvoided);
        QVERIFY(!host.innerWidget()->refreshTimer()->isActive());
        QVERIFY(host.statusBanner()->text().contains(QStringLiteral("igcl_load_error")));
    }

    // 2. Live open + deterministic power refresh + auto-poll toggle + temporary context lifetime safety
    auto okIgcl = std::make_shared<MockIgclBackend>();
    okIgcl->adapters.push_back(R8ArcAdapterInfo(0u, 1u, "Intel Arc A770"));
    okIgcl->snap.power.valid = true;
    okIgcl->snap.power.gpuEnergyJ = 50.0;
    okIgcl->snap.power.vramEnergyJ = 10.0;
    okIgcl->snap.power.gpuTempC = 61.5;

    {
        std::unique_ptr<R9D02ArcMonitorHost> host;
        {
            R9PanelLiveContext tempCtx;
            tempCtx.suppressDialogs = true;
            tempCtx.transports.igcl = okIgcl;
            host.reset(new R9D02ArcMonitorHost(tempCtx));
        }
        // tempCtx is destroyed here; host must hold its own shared_ptr copy!
        QCOMPARE(okIgcl->initCalls, 0u);
        host->show();

        const R8ArcOpenResult openOk = host->openLive();
        QCOMPARE(openOk.error, 0);
        // Auto-poll stays OFF by default until user enables checkbox
        QVERIFY(!host->autoPollCheckBox()->isChecked());
        QVERIFY(!host->innerWidget()->refreshTimer()->isActive());

        QCOMPARE(host->refreshOnce(1000000000LL).error, 0);
        okIgcl->snap.power.gpuEnergyJ = 150.0;
        okIgcl->snap.power.vramEnergyJ = 25.0;
        const R8ArcRefreshResult r1 = host->refreshOnce(1500000000LL);
        QCOMPARE(r1.error, 0);
        QVERIFY(host->innerWidget()->textBrowser()->toPlainText().contains(QStringLiteral("200.00 W")));
        QVERIFY(host->innerWidget()->textBrowser()->toPlainText().contains(QStringLiteral("30.00 W")));

        host->autoPollCheckBox()->setChecked(true);
        QVERIFY(host->innerWidget()->refreshTimer()->isActive());
        host->close();
        QVERIFY(!host->innerWidget()->refreshTimer()->isActive());
        QCOMPARE(okIgcl->closeCalls, 1u);
    }
    // Destructor must not double-close after closeEvent!
    QCOMPARE(okIgcl->closeCalls, 1u);

    // 3. Offline capture JSON load (ZERO live backend calls!) + Export
    auto untouchedIgcl = std::make_shared<MockIgclBackend>();
    R9PanelLiveContext offCtx;
    offCtx.suppressDialogs = true;
    offCtx.transports.igcl = untouchedIgcl;
    R9D02ArcMonitorHost offHost(offCtx);

    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString capPath = tmpDir.filePath(QStringLiteral("arc_capture.json"));
    const QString capJson = QStringLiteral(
        "{\"inputs\":{\"gpu_energy_0_j\":10.0,\"gpu_energy_1_j\":60.0,"
        "\"vram_energy_0_j\":2.0,\"vram_energy_1_j\":12.0,"
        "\"dt_ns\":500000000,\"gpu_temp_c\":55.5,\"gpu_freq_mhz\":2100.0}}");
    QVERIFY(writeTextFile(capPath, capJson));

    QString err;
    QVERIFY(offHost.loadOfflineCaptureFile(capPath, &err));
    QVERIFY(offHost.hasOfflineData());
    QCOMPARE(untouchedIgcl->initCalls, 0u);
    QCOMPARE(untouchedIgcl->sampleCalls, 0u);
    QVERIFY(offHost.innerWidget()->textBrowser()->toPlainText().contains(QStringLiteral("100.00 W")));
    QVERIFY(offHost.innerWidget()->textBrowser()->toPlainText().contains(QStringLiteral("20.00 W")));

    const QString exportPath = tmpDir.filePath(QStringLiteral("arc_report.txt"));
    QVERIFY(offHost.exportReport(exportPath, &err));
    QVERIFY(readTextFile(exportPath).contains(QStringLiteral("100.00 W")));

    // Offline ctl_init_result error capture
    QVERIFY(offHost.loadOfflineCaptureJson(QStringLiteral("{\"ctl_init_result\":\"0x40000026\"}"), &err));
    QVERIFY(offHost.innerWidget()->textBrowser()->toPlainText().contains(QStringLiteral("igcl_load_error")));
    QCOMPARE(untouchedIgcl->initCalls, 0u);
}

void R9D02GuiTest::testCryoCoolerHostPortsTelemetryGatedWritesResetAndOffline() {
    auto cryo = std::make_shared<MockCryoTransport>();
    auto serial = std::make_shared<MockSerialTransport>();
    serial->ports = {"/dev/ttyACM0", "/dev/ttyUSB1"};
    cryo->replies[0x00u] = (1u << 0) | (1u << 1) | (1u << 12) | (1u << 17);
    cryo->replies[0x0Au] = 0x0501u; // FW 1.005
    cryo->replies[0x23u] = 211u;    // 10.000 V
    cryo->replies[0x24u] = 47u;     // 10.098 A

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.cryo = cryo;
    ctx.transports.serial = serial;

    R9D02CryoCoolerHost host(ctx);
    QCOMPARE(host.objectName(), QStringLiteral("r9D02CryoCoolerPanel"));
    QCOMPARE(cryo->openCalls, 0u);
    QCOMPARE(serial->enumCalls, 0u);
    QVERIFY(!host.applyButton()->isEnabled());
    QVERIFY(!host.resetButton()->isEnabled());

    // 1. Port scan (`ports`)
    const QStringList ports = host.scanPorts();
    QCOMPARE(ports.size(), 2);
    QCOMPARE(host.portCombo()->count(), 2);
    QCOMPARE(host.portCombo()->itemText(0), QStringLiteral("/dev/ttyACM0"));

    // 2. Connect + Telemetry (`telemetry`) + Heartbeat (`heartbeat`)
    host.show();
    QCOMPARE(host.connectPort(QStringLiteral("/dev/ttyACM0")), 0);
    QCOMPARE(QString::fromStdString(cryo->lastPort), QStringLiteral("/dev/ttyACM0"));
    QVERIFY(host.applyButton()->isEnabled());
    QVERIFY(host.resetButton()->isEnabled());

    QCOMPARE(host.pollTelemetry(), 0);
    QCOMPARE(host.innerWidget()->telemetryValueLabel(1)->text(), QStringLiteral("1.005"));
    QCOMPARE(host.innerWidget()->telemetryValueLabel(6)->text(), QStringLiteral("10.000"));
    QCOMPARE(host.innerWidget()->heartbeatValueLabel(0)->text(), QStringLiteral("true"));
    QCOMPARE(host.innerWidget()->heartbeatValueLabel(12)->text(), QStringLiteral("true"));
    QCOMPARE(host.pollHeartbeat(), 0);

    // 3. Apply gate: cancelled confirmation MUST send ZERO frames (both host & inner button!)
    unsigned confirmCount = 0u;
    host.setConfirmHook([&](const QString &, const QString &) {
        ++confirmCount;
        return false;
    });
    cryo->sentCmds.clear();
    QCOMPARE(host.applySettingsWithConfirm(), -ECANCELED);
    QCOMPARE(confirmCount, 1u);
    QCOMPARE(cryo->sentCmds.size(), static_cast<std::size_t>(0u));

    QTest::mouseClick(host.innerWidget()->applyButton(), Qt::LeftButton);
    QCOMPARE(confirmCount, 2u);
    QCOMPARE(cryo->sentCmds.size(), static_cast<std::size_t>(0u));

    // 4. Invalid setting rejected BEFORE confirmation dialog & ZERO writes
    host.setConfirmHook([&](const QString &, const QString &) {
        ++confirmCount;
        return true;
    });
    host.innerWidget()->settingLineEdit(0)->setText(QStringLiteral("999"));
    QCOMPARE(host.applySettingsWithConfirm(), -EINVAL);
    QCOMPARE(confirmCount, 2u); // Confirm hook NOT invoked on invalid input
    QCOMPARE(cryo->sentCmds.size(), static_cast<std::size_t>(0u));

    // 5. Valid custom apply confirmed -> 9 write frames sent (D02-05: SetPowerLevel 0x1D LAST!)
    host.innerWidget()->settingLineEdit(0)->setText(QStringLiteral("128"));
    QCOMPARE(host.applySettingsWithConfirm(), 0);
    QCOMPARE(confirmCount, 3u);
    QCOMPARE(cryo->sentCmds.size(), static_cast<std::size_t>(9u));
    QCOMPARE(cryo->sentCmds[0], static_cast<std::uint8_t>(R8CryoCmd::SetSetpointOffset));
    QCOMPARE(cryo->sentCmds[8], static_cast<std::uint8_t>(R8CryoCmd::SetPowerLevel));

    // W-04 regression: setSuppressDialogs(false) preserves env-var suppression when OCTOOL_SUPPRESS_DIALOGS=1.
    {
        const QByteArray prevEnv = qgetenv("OCTOOL_SUPPRESS_DIALOGS");
        qputenv("OCTOOL_SUPPRESS_DIALOGS", "1");
        host.setSuppressDialogs(false);
        QVERIFY(r9DialogsSuppressed(false));
        if (prevEnv.isEmpty()) qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
        else qputenv("OCTOOL_SUPPRESS_DIALOGS", prevEnv);
        host.setSuppressDialogs(true);
    }

    // 5b. Unregulated preset apply confirmed -> 9 preset write frames sent
    cryo->sentCmds.clear();
    host.innerWidget()->unregulatedCheckBox()->setChecked(true);
    QCOMPARE(host.applySettingsWithConfirm(), 0);
    QCOMPARE(confirmCount, 4u);
    QCOMPARE(cryo->sentCmds.size(), static_cast<std::size_t>(9u));
    host.innerWidget()->unregulatedCheckBox()->setChecked(false);

    // 6. Enable Cryo toggle gated by r9ConfirmHardwareWrite
    host.setConfirmHook([&](const QString &, const QString &) {
        ++confirmCount;
        return false;
    });
    cryo->sentCmds.clear();
    host.innerWidget()->enableCryoCheckBox()->setChecked(true);
    QVERIFY(!host.innerWidget()->enableCryoCheckBox()->isChecked()); // reverted!
    QCOMPARE(cryo->sentCmds.size(), static_cast<std::size_t>(0u));

    host.setConfirmHook([&](const QString &, const QString &) {
        ++confirmCount;
        return true;
    });
    host.innerWidget()->enableCryoCheckBox()->setChecked(true);
    QVERIFY(host.innerWidget()->enableCryoCheckBox()->isChecked());
    QCOMPARE(cryo->sentCmds.size(), static_cast<std::size_t>(3u));
    QVERIFY(host.innerWidget()->heartbeatTimer()->isActive());

    // 7. Reset Board (`reset`, opcode 0x1E) gated by r9ConfirmHardwareWrite
    host.setConfirmHook([&](const QString &, const QString &) {
        ++confirmCount;
        return false;
    });
    cryo->sentCmds.clear();
    cryo->sentPayloads.clear();
    QCOMPARE(host.resetBoardWithConfirm(), -ECANCELED);
    QCOMPARE(cryo->sentCmds.size(), static_cast<std::size_t>(0u));

    host.setConfirmHook([&](const QString &, const QString &) {
        ++confirmCount;
        return true;
    });
    QCOMPARE(host.resetBoardWithConfirm(), 0);
    QCOMPARE(cryo->sentCmds.size(), static_cast<std::size_t>(1u));
    QCOMPARE(cryo->sentCmds[0], static_cast<std::uint8_t>(R8CryoCmd::ResetBoard));
    QCOMPARE(cryo->sentPayloads[0], static_cast<std::uint32_t>(1u));

    // 8. Close cleans up timers and closes port once
    host.close();
    QVERIFY(!host.innerWidget()->heartbeatTimer()->isActive());
    QCOMPARE(cryo->closeCalls, 1u);

    // 9. Detached offline capture JSON + Export JSON (ZERO live transport calls)
    R9PanelLiveContext offCtx;
    offCtx.suppressDialogs = true;
    R9D02CryoCoolerHost offHost(offCtx);

    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString capPath = tmpDir.filePath(QStringLiteral("cryo_capture.json"));
    const QString capJson = QStringLiteral(
        "{\"heartbeat_bits\":4097,\"tec_voltage_raw\":211,\"tec_current_raw\":47,"
        "\"fw_version_raw\":1281,\"tec_temp_c\":-5.25,\"power_level\":200}");
    QVERIFY(writeTextFile(capPath, capJson));

    QString err;
    QVERIFY(offHost.loadOfflineCaptureFile(capPath, &err));
    QVERIFY(offHost.hasOfflineData());
    QCOMPARE(offHost.innerWidget()->telemetryValueLabel(1)->text(), QStringLiteral("1.005"));
    QCOMPARE(offHost.innerWidget()->telemetryValueLabel(2)->text(), QStringLiteral("-5.25"));
    QCOMPARE(offHost.innerWidget()->telemetryValueLabel(6)->text(), QStringLiteral("10.000"));
    QCOMPARE(offHost.innerWidget()->heartbeatValueLabel(0)->text(), QStringLiteral("true"));
    QCOMPARE(offHost.innerWidget()->heartbeatValueLabel(12)->text(), QStringLiteral("true"));

    const QString expPath = tmpDir.filePath(QStringLiteral("cryo_export.json"));
    QVERIFY(offHost.exportTelemetryJson(expPath, &err));
    const QJsonDocument exported = QJsonDocument::fromJson(readTextFile(expPath).toUtf8());
    QVERIFY(exported.isObject());
    QCOMPARE(exported.object().value(QStringLiteral("panel")).toString(),
             QStringLiteral("r9D02CryoCoolerPanel"));
}

void R9D02GuiTest::testSerialMonitorHostPortsGatedSendRecordSviSlewAndExport() {
    auto serial = std::make_shared<MockSerialTransport>();
    serial->ports = {"/dev/ttyUSB0"};
    serial->rx = {'O', 'K', '!'};
    serial->capture = {0x34u, 0x12u, 0xCDu, 0xABu};

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.serial = serial;

    R9D02SerialMonitorHost host(ctx);
    QCOMPARE(host.objectName(), QStringLiteral("r9D02SerialMonitorPanel"));
    QCOMPARE(serial->enumCalls, 0u);
    QCOMPARE(serial->openCalls, 0u);

    // 1. Scan & open ports (`ports`) + poll RX
    host.show();
    QCOMPARE(host.scanAndOpenPorts(), 0);
    QCOMPARE(serial->enumCalls, 1u);
    QCOMPARE(serial->openCalls, 1u);
    host.pollReceiveOnce();
    QCOMPARE(host.innerWidget()->textBrowser()->toPlainText(), QStringLiteral("OK!"));

    // 2. Gated `send` via r9ConfirmHardwareWrite (host & inner button!)
    unsigned confirmCount = 0u;
    host.setConfirmHook([&](const QString &, const QString &) {
        ++confirmCount;
        return false;
    });
    host.innerWidget()->dataEdit()->setText(QStringLiteral("PING"));
    QCOMPARE(host.sendWithConfirm(), -ECANCELED);
    QCOMPARE(confirmCount, 1u);
    QVERIFY(serial->txLog.empty());

    QTest::mouseClick(host.innerWidget()->sendButton(), Qt::LeftButton);
    QCOMPARE(confirmCount, 2u);
    QVERIFY(serial->txLog.empty());

    host.setConfirmHook([&](const QString &, const QString &) {
        ++confirmCount;
        return true;
    });
    QCOMPARE(host.sendWithConfirm(), 0);
    QCOMPARE(confirmCount, 3u);
    QCOMPARE(QString::fromUtf8(reinterpret_cast<const char *>(serial->txLog.data()),
                               static_cast<int>(serial->txLog.size())),
             QStringLiteral("PING"));

    // 3. Record (`record`)
    QCOMPARE(host.runRecordCapture(), 0);
    QVERIFY(host.lastExportContent().contains(QStringLiteral("52,\n18,\n")));

    // 4. Live Slew Rate (`slew-rate`) + pure QPainter curve render (no chart add-on module)
    const R8SerialSlewResult slewLive = host.runLiveSlewRate(4u);
    QCOMPARE(slewLive.error, 0);
    QCOMPARE(slewLive.samples.size(), static_cast<std::size_t>(2u));
    QCOMPARE(slewLive.samples[0].timeNs, 440.0);
    QCOMPARE(slewLive.samples[0].rawCode, static_cast<double>(0x1234u));
    QCOMPARE(slewLive.samples[1].rawCode, static_cast<double>(0xABCDu));
    QCOMPARE(host.slewCurveWidget()->seriesCount(), 1);
    // W-01 regression: R9SimpleCurveWidget has Q_OBJECT and supports qobject_cast.
    QObject *curveObj = host.slewCurveWidget();
    QVERIFY(qobject_cast<R9SimpleCurveWidget *>(curveObj) == host.slewCurveWidget());
    const QPixmap plotShot = host.slewCurveWidget()->grab();
    QVERIFY(!plotShot.isNull() && plotShot.width() > 0 && plotShot.height() > 0);
    QVERIFY(host.slewCurveWidget()->paintCount() >= 1u);

    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    QString err;
    const QString slewExportPath = tmpDir.filePath(QStringLiteral("slew_export.csv"));
    QVERIFY(host.exportData(slewExportPath, &err));
    QVERIFY(readTextFile(slewExportPath).contains(QStringLiteral("440.0,4660")));

    // Close cleanly
    host.close();
    QCOMPARE(serial->closeCalls, 1u);

    // 5. Detached offline SVI decode & offline Slew Rate (ZERO serial transport calls!)
    auto untouchedSerial = std::make_shared<MockSerialTransport>();
    R9PanelLiveContext offCtx;
    offCtx.suppressDialogs = true;
    offCtx.transports.serial = untouchedSerial;
    R9D02SerialMonitorHost offHost(offCtx);

    // Empty SVI input safely returns -ENODATA
    QCOMPARE(offHost.decodeOfflineSviCsv(QString()).error, -ENODATA);

    // Valid SVI3 Write packet decoded offline from file (with reg name & real SVT Ack)
    const QString sviCsv = makeValidSviCsv(0x27u, 0x5Cu, 0x05u);
    const QString sviPath = tmpDir.filePath(QStringLiteral("decode.csv"));
    QVERIFY(writeTextFile(sviPath, sviCsv));
    QVERIFY(offHost.loadOfflineSviFile(sviPath, &err));
    QCOMPARE(offHost.lastSviResult().error, 0);
    QCOMPARE(offHost.lastSviResult().packets.size(), static_cast<std::size_t>(1u));
    QCOMPARE(offHost.lastSviResult().packets[0].regIndex, static_cast<std::uint8_t>(0x27u));
    QCOMPARE(QString::fromStdString(offHost.lastSviResult().packets[0].regName), QStringLiteral("OCP_THRESH"));
    QCOMPARE(offHost.lastSviResult().packets[0].data, static_cast<std::uint8_t>(0x5Cu));
    QCOMPARE(offHost.lastSviResult().packets[0].crc, static_cast<std::uint8_t>(0x05u));
    QVERIFY(offHost.lastSviResult().packets[0].slaveAck);
    QCOMPARE(QString::fromStdString(offHost.lastSviResult().packets[0].ackStatus),
             QStringLiteral("Completed Ack"));

    // Offline Slew Rate JSON capture
    const QString slewJsonPath = tmpDir.filePath(QStringLiteral("slew_capture.json"));
    QVERIFY(writeTextFile(slewJsonPath, QStringLiteral("{\"bytes\":[52, 18, 205, 171]}")));
    QVERIFY(offHost.loadOfflineSlewFile(slewJsonPath, &err));
    QCOMPARE(offHost.lastSlewResult().samples.size(), static_cast<std::size_t>(2u));
    QCOMPARE(offHost.slewCurveWidget()->seriesCount(), 1);

    QCOMPARE(untouchedSerial->enumCalls, 0u);
    QCOMPARE(untouchedSerial->openCalls, 0u);
    QCOMPARE(untouchedSerial->captureCalls, 0u);
    QCOMPARE(untouchedSerial->writeCalls, 0u);
}

void R9D02GuiTest::testWheaMonitorHostLiveMceFallbackOfflineParseAndExport() {
    auto whea = std::make_shared<MockWheaSource>();
    whea->mceLines = {
        "machinecheck0 check_interval=300 tolerant=1",
        "edac/mc0 name=imc0 ce_count=0 ue_count=0"
    };

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.whea = whea;

    R9D02WheaMonitorHost host(ctx);
    QCOMPARE(host.objectName(), QStringLiteral("r9D02WheaMonitorPanel"));
    QCOMPARE(whea->fetchXmlCalls, 0u);
    QCOMPARE(whea->fetchMceCalls, 0u);
    QCOMPARE(whea->fetchRasCalls, 0u);
    QVERIFY(!host.innerWidget()->pollTimer()->isActive());
    host.show();

    // 1. Live poll with Linux MCE/EDAC fallback (unpopulated RAS preserves legacy banner)
    const R8WheaReport mceRep = host.pollLive();
    QVERIFY(mceRep.linuxMceFallbackUsed);
    QCOMPARE(QString::fromStdString(mceRep.status), QStringLiteral("linux_mce_fallback"));
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("Linux MCE/EDAC fallback active")));
    QVERIFY(host.innerWidget()->textBrowser()->toPlainText().contains(QStringLiteral("edac/mc0")));

    // 1b. Live poll with structured Linux RAS / EDAC / APEI / kmsg summary
    R8LinuxRasSummary ras;
    ras.kmsgAccessible = true;
    R8LinuxEdacMcInfo mc0;
    mc0.id = "mc0";
    mc0.mcName = "Intel_10nm Socket#0 IMC#0";
    mc0.sizeMb = 32768u;
    mc0.secondsSinceReset = 11400u;
    R8LinuxEdacDimmInfo d0;
    d0.id = "dimm0";
    d0.label = "CPU_SrcID#0_MC#0_Chan#0_DIMM#0";
    d0.memType = "Unbuffered-DDR5";
    d0.edacMode = "SECDED";
    d0.sizeMb = 32768u;
    mc0.dimms.push_back(d0);
    ras.memoryControllers.push_back(mc0);
    R8LinuxKmsgParseState rasState;
    r8ParseLinuxKmsgLine(
        "4,46366,643060641,-;EDAC MC0: 0 CE memory read error on CPU_SrcID#0_MC#0_Chan#0_DIMM#0 (SystemAddress:0x349fe9a80)",
        ras, rasState);
    r8ParseLinuxKmsgLine(
        "6,46370,643098000,-;{129}[Hardware Error]: event severity: corrected",
        ras, rasState);
    r8ParseLinuxKmsgLine(
        "6,46371,643098001,-;{129}[Hardware Error]:   DIMM location: NODE 0 CPU0_DIMM_A1",
        ras, rasState);
    r8ParseLinuxKmsgLine(
        "4,46372,643098010,-;core: [Hardware Error]: Machine check events logged",
        ras, rasState);
    r8FinalizeLinuxRasSummary(ras, rasState);

    whea->enableRasSummary = true;
    whea->rasSummary = ras;
    const R8WheaReport rasRep = host.pollLive();
    QVERIFY(rasRep.linuxMceFallbackUsed);
    QCOMPARE(QString::fromStdString(rasRep.status), QStringLiteral("linux_mce_fallback"));
    QCOMPARE(rasRep.totalRecentBootErrors, static_cast<std::size_t>(1u));
    QVERIFY(rasRep.linuxRas.populated);
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("CE: 1")));
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("UE: 0")));
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("MCE: 1")));
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("MCs: 1")));
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("CPU_SrcID#0_MC#0_Chan#0_DIMM#0")));
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("NODE 0 CPU0_DIMM_A1")));
    QVERIFY(host.innerWidget()->textBrowser()->toPlainText().contains(
        QStringLiteral("Linux RAS / EDAC / kmsg Summary:")));
    QVERIFY(host.innerWidget()->textBrowser()->toPlainText().contains(QStringLiteral("edac/mc0")));
    whea->enableRasSummary = false;

    // 2. Live poll with populated EVTX XML + resolver
    whea->xmlLines = {
        "<Event><System><EventID>12</EventID><TimeCreated SystemTime='2026-12-26T08:00:00.000Z'/></System></Event>",
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T08:05:00.000Z' 'ApicId'>8< Execution ProcessID='77'</Event>"
    };
    const R8WheaReport liveRep = host.pollLive();
    QCOMPARE(liveRep.totalRecentBootErrors, static_cast<std::size_t>(1u));
    QCOMPARE(liveRep.recentBoot[0].threadId, 4);
    QCOMPARE(QString::fromStdString(liveRep.recentBoot[0].processName), QStringLiteral("worker_77"));

    // Auto-poll toggle & clean close
    host.autoPollCheckBox()->setChecked(true);
    QVERIFY(host.innerWidget()->pollTimer()->isActive());
    host.close();
    QVERIFY(!host.innerWidget()->pollTimer()->isActive());

    // 3. Offline parse (raw XML text & JSON capture file) with ZERO live source calls!
    auto untouchedWhea = std::make_shared<MockWheaSource>();
    R9PanelLiveContext offCtx;
    offCtx.suppressDialogs = true;
    offCtx.transports.whea = untouchedWhea;
    R9D02WheaMonitorHost offHost(offCtx);

    const QString offlineXml = QStringLiteral(
        "<Event><System><EventID>12</EventID><TimeCreated SystemTime='2026-12-26T09:00:00.000Z'/></System></Event>\n"
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T08:30:00.000Z' 'ApicId'>2< Execution ProcessID='10'</Event>\n"
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T08:30:00.000Z' 'ApicId'>2< Execution ProcessID='10'</Event>\n"
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T09:10:00.000Z' 'ApicId'>4< Execution ProcessID='22'</Event>\n"
        "<Event>Microsoft-Windows-WHEA-Logger malformed_record_without_ts</Event>\n");

    const R8WheaReport parsed = offHost.parseOfflineText(offlineXml);
    QCOMPARE(QString::fromStdString(parsed.status), QStringLiteral("ok"));
    QCOMPARE(parsed.totalRecentBootErrors, static_cast<std::size_t>(1u));
    QCOMPARE(parsed.previousBoot.size(), static_cast<std::size_t>(1u)); // deduplicated!
    QCOMPARE(parsed.malformedRecordsSkipped, static_cast<std::size_t>(1u));

    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString jsonLogPath = tmpDir.filePath(QStringLiteral("whea_capture.json"));
    const QString jsonLog = QStringLiteral(
        "{\"xml_lines\":["
        "\"<Event><System><EventID>12</EventID><TimeCreated SystemTime='2026-12-26T10:00:00.000Z'/></System></Event>\","
        "\"<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-26T10:01:00.000Z' 'ApicId'>6< Execution ProcessID='55'</Event>\""
        "]}");
    QVERIFY(writeTextFile(jsonLogPath, jsonLog));

    QString err;
    QVERIFY(offHost.loadOfflineFile(jsonLogPath, &err));
    QCOMPARE(offHost.lastReport().totalRecentBootErrors, static_cast<std::size_t>(1u));

    const QString expPath = tmpDir.filePath(QStringLiteral("whea_report.txt"));
    QVERIFY(offHost.exportReport(expPath, &err));
    QVERIFY(readTextFile(expPath).contains(QStringLiteral("Total WHEA Errors this boot: 1")));

    QCOMPARE(untouchedWhea->fetchXmlCalls, 0u);
    QCOMPARE(untouchedWhea->fetchMceCalls, 0u);
    QCOMPARE(untouchedWhea->fetchRasCalls, 0u);
}

QTEST_MAIN(R9D02GuiTest)
#include "r9_d02_gui_test.moc"
