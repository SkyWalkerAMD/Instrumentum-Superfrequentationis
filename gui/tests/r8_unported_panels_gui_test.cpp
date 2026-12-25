// SPDX-License-Identifier: GPL-2.0-only
#include "r8_unported_panels_widget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPushButton>
#include <QSlider>
#include <QTextBrowser>
#include <QTimer>
#include <QtTest/QtTest>

#include <array>
#include <cerrno>
#include <map>
#include <string>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

class GuiTestClock final : public R8Clock {
public:
    std::uint64_t now = 0;
    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        now += us;
        return 0;
    }
};

class GuiMockIgcl final : public R8IgclBackend {
public:
    std::uint32_t initCtlRc = 0;
    std::vector<R8ArcAdapterInfo> adapters;
    R8ArcTelemetrySnapshot snap;
    unsigned closeCalls = 0;

    int init(std::uint32_t &ctlResult) override {
        ctlResult = initCtlRc;
        return 0;
    }
    int enumerateAdapters(std::vector<R8ArcAdapterInfo> &out) override {
        out = adapters;
        return 0;
    }
    int setOverclockWaiver(std::uint32_t) override { return 0; }
    int readTelemetrySample(std::uint32_t, R8ArcTelemetrySnapshot &out) override {
        out = snap;
        return 0;
    }
    void close() override { ++closeCalls; }
};

class GuiMockCryo final : public R8CryoTransport {
public:
    int openErr = 0;
    std::map<std::uint8_t, std::uint32_t> replies;
    std::vector<std::uint8_t> sentCmds;
    unsigned closeCalls = 0;

    int openDevice(const std::string &) override { return openErr; }
    int exchangeFrame(const std::uint8_t tx[8], std::uint8_t rx[8]) override {
        const std::uint8_t cmd = tx[1];
        sentCmds.push_back(cmd);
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

class GuiMockSmbus final : public R8SmbusI2cTransport {
public:
    std::map<std::uint8_t, R8BusProbeStatus> probes;
    std::map<std::uint8_t, bool> aura;
    std::vector<std::uint8_t> lastDataBytes;

    R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag) override {
        const auto it = probes.find(address);
        const auto st = (it != probes.end()) ? it->second : R8BusProbeStatus::Miss;
        if (diag) diag->error = (st == R8BusProbeStatus::BusError) ? -EIO : 0;
        return st;
    }
    int readByte(std::uint8_t address, std::uint8_t, std::uint8_t &out, R8BusStatus *) override {
        out = 0;
        if (aura.count(address) && aura[address]) {
            out = 0x5Au;
            return 0;
        }
        return -ENXIO;
    }
    int writeByte(std::uint8_t, std::uint8_t cmd, std::uint8_t value, R8BusStatus *) override {
        if (cmd == 0x01u) lastDataBytes.push_back(value);
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override {
        out = 0;
        return -ENOSYS;
    }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override { return 0; }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *) override {
        return -ENOSYS;
    }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t, R8BusStatus *) override {
        return 0;
    }
    int resetController() override { return 0; }
};

class GuiMockSerial final : public R8SerialTransport {
public:
    std::vector<std::string> ports;
    std::vector<std::uint8_t> rx;
    std::vector<std::uint8_t> capture;
    std::vector<std::uint8_t> txLog;

    std::vector<std::string> enumeratePorts() override { return ports; }
    int openPort(const std::string &, std::uint32_t, std::uint32_t) override { return 0; }
    int writeBytes(const std::uint8_t *data, std::size_t len) override {
        txLog.insert(txLog.end(), data, data + len);
        return 0;
    }
    int readAvailable(std::vector<std::uint8_t> &out) override {
        out = rx;
        rx.clear();
        return 0;
    }
    int captureBound(std::size_t, std::vector<std::uint8_t> &out) override {
        out = capture;
        return 0;
    }
    void closePort() override {}
};

class GuiMockWhea final : public R8WheaLogSource {
public:
    std::vector<std::string> lines;
    int fetchEventXmlLines(std::vector<std::string> &out) override {
        out = lines;
        return 0;
    }
    int resolveApicToThread(std::uint32_t apicId, int &threadIdOut) override {
        threadIdOut = static_cast<int>(apicId / 2u);
        return 0;
    }
    int resolvePidToName(std::uint32_t pid, std::string &nameOut) override {
        nameOut = "proc_" + std::to_string(pid);
        return 0;
    }
};

class GuiMockEc final : public R8EcTransport {
public:
    std::array<std::array<std::uint8_t, 256>, 8> pages;
    std::map<std::uint32_t, std::array<std::uint8_t, 4>> regs;
    std::map<std::uint32_t, std::uint16_t> mfrSubs;
    std::uint8_t activePage = 0;
    std::uint8_t lastSub = 0;
    unsigned stops = 0;
    unsigned starts = 0;

    GuiMockEc() {
        for (std::size_t i = 0; i < pages.size(); ++i) pages[i].fill(0);
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        out = (bank == 0 && offset == 0x01) ? 0x80u : pages[bank][offset];
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        pages[bank][offset] = value;
        if (bank == 0 && offset == 0x00) handleSmb(value);
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        out = static_cast<std::uint16_t>(pages[bank][offset] | (pages[bank][offset + 1] << 8));
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        pages[bank][offset] = static_cast<std::uint8_t>(value & 0xFFu);
        pages[bank][offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
        return 0;
    }
    int stopEc() override { ++stops; pages[4][0] = 0; return 0; }
    int startEc() override { ++starts; pages[4][0] = 2; return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOSYS; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOSYS; }

    void setRegByte(std::uint8_t bank, std::uint8_t addr, std::uint8_t reg, std::uint8_t v) {
        regs[(static_cast<std::uint32_t>(bank) << 16) | (static_cast<std::uint32_t>(addr) << 8) | reg][0] = v;
    }
    void setRegWord(std::uint8_t page, std::uint8_t addr, std::uint8_t reg, std::uint16_t v) {
        const std::uint32_t k = (static_cast<std::uint32_t>(page) << 16) | (static_cast<std::uint32_t>(addr) << 8) | reg;
        regs[k][0] = static_cast<std::uint8_t>(v & 0xFFu);
        regs[k][1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    }
    void setMfrSub(std::uint8_t page, std::uint8_t addr, std::uint8_t sub, std::uint16_t v) {
        mfrSubs[(static_cast<std::uint32_t>(page) << 16) | (static_cast<std::uint32_t>(addr) << 8) | sub] = v;
    }

private:
    void handleSmb(std::uint8_t op) {
        const std::uint8_t addr = pages[0][0x02];
        const std::uint8_t reg = pages[0][0x03];
        const std::uint8_t mux = pages[0][0x28];
        const std::uint8_t bank = (mux != 0) ? mux : activePage;
        const std::uint32_t key = (static_cast<std::uint32_t>(bank) << 16) | (static_cast<std::uint32_t>(addr) << 8) | reg;
        if (op == 0x06) {
            if (reg == 0x00) activePage = pages[0][0x04];
            regs[key][0] = pages[0][0x04];
        } else if (op == 0x07) {
            pages[0][0x04] = regs.count(key) ? regs[key][0] : 0u;
        } else if (op == 0x08) {
            regs[key][0] = pages[0][0x04];
            regs[key][1] = pages[0][0x05];
        } else if (op == 0x09) {
            pages[0][0x04] = regs.count(key) ? regs[key][0] : 0u;
            pages[0][0x05] = regs.count(key) ? regs[key][1] : 0u;
        } else if (op == 0x0A && reg == 0xCD) {
            if (pages[0][0x04] == 0x01u) {
                const std::uint32_t mk = (static_cast<std::uint32_t>(activePage) << 16) | (static_cast<std::uint32_t>(addr) << 8) | pages[0][0x05];
                mfrSubs[mk] = static_cast<std::uint16_t>(pages[0][0x06] | (pages[0][0x07] << 8));
            } else if (pages[0][0x04] == 0x00u && pages[0][0x05] != 0x00u) {
                lastSub = pages[0][0x05];
            }
        } else if (op == 0x0B && reg == 0xCD) {
            const std::uint32_t mk = (static_cast<std::uint32_t>(activePage) << 16) | (static_cast<std::uint32_t>(addr) << 8) | lastSub;
            const std::uint16_t v = mfrSubs.count(mk) ? mfrSubs[mk] : 0u;
            pages[0][0x04] = 0x00u;
            pages[0][0x05] = lastSub;
            pages[0][0x06] = static_cast<std::uint8_t>(v & 0xFFu);
            pages[0][0x07] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
        }
    }
};

} // namespace

class R8UnportedPanelsGuiTest : public QObject {
    Q_OBJECT
private slots:
    void testArcMonitorWidget();
    void testCryoCoolerWidget();
    void testDramRgbWidget();
    void testSerialMonWidget();
    void testWheaMonitorWidget();
    void testForceSensorCompatWidgets();
    void testAm5TunersWidget();
    void testAm5VrmModuleBothInstances();
};

void R8UnportedPanelsGuiTest::testArcMonitorWidget() {
    // Error path: 0x40000026 stub MUST NOT exit process
    GuiMockIgcl failBackend;
    failBackend.initCtlRc = 0x40000026u;
    R8ArcMonitorWidget failW(&failBackend);
    failW.setSuppressDialogs(true);
    QCOMPARE(failW.windowTitle(), QStringLiteral("ARC Monitor"));
    const auto openErr = failW.openMonitor();
    QCOMPARE(openErr.error, -ENODEV);
    QVERIFY(openErr.processExitAvoided);
    QCOMPARE(failW.lastDialogMessage(), QStringLiteral("No Device!"));
    QVERIFY(!failW.refreshTimer()->isActive());

    // Happy path + clean closeEvent ctlClose()
    GuiMockIgcl okBackend;
    okBackend.adapters.push_back(R8ArcAdapterInfo(0, 1u, "Arc A770"));
    okBackend.snap.power.valid = true;
    okBackend.snap.power.gpuEnergyJ = 50.0;
    okBackend.snap.power.vramEnergyJ = 10.0;
    okBackend.snap.power.gpuTempC = 60.0;
    R8ArcMonitorWidget okW(&okBackend);
    okW.setSuppressDialogs(true);
    okW.show();
    QCOMPARE(okW.openMonitor().error, 0);
    QVERIFY(okW.refreshTimer()->isActive());
    QCOMPARE(okW.pollOnce(1000000000LL).error, 0);
    okBackend.snap.power.gpuEnergyJ = 150.0;
    okBackend.snap.power.vramEnergyJ = 25.0;
    const auto r1 = okW.pollOnce(1500000000LL);
    QCOMPARE(r1.error, 0);
    QVERIFY(okW.textBrowser()->toPlainText().contains(QStringLiteral("200.00 W")));
    okW.close();
    QVERIFY(!okW.refreshTimer()->isActive());
    QCOMPARE(okBackend.closeCalls, 1u);
}

void R8UnportedPanelsGuiTest::testCryoCoolerWidget() {
    // Disconnected safety (zero SIGSEGV!)
    R8CryoCoolerWidget noDev(nullptr);
    noDev.setSuppressDialogs(true);
    QCOMPARE(noDev.windowTitle(), QStringLiteral("Cryo Cooler"));
    QCOMPARE(noDev.settingLineEdit(5)->text(), QStringLiteral("20.000"));
    QCOMPARE(noDev.connectPort(QStringLiteral("COM4")), -ENODEV);
    QVERIFY(!noDev.applyButton()->isEnabled());

    // Connected: telemetry, 18 heartbeat flags, Enable Cryo + Unregulated via Apply
    GuiMockCryo tr;
    tr.replies[0x00u] = (1u << 0) | (1u << 12) | (1u << 17);
    tr.replies[0x0Au] = 0x0501u;
    tr.replies[0x23u] = 211u;
    tr.replies[0x24u] = 47u;
    R8CryoCoolerWidget w(&tr, R8CryoCrcMode::SafeUnsigned, true);
    w.setSuppressDialogs(true);
    w.show();
    QCOMPARE(w.connectPort(QStringLiteral("COM4")), 0);
    QVERIFY(w.applyButton()->isEnabled());
    QCOMPARE(w.pollTelemetryOnce(), 0);
    QCOMPARE(w.telemetryValueLabel(1)->text(), QStringLiteral("1.005"));
    QCOMPARE(w.heartbeatValueLabel(0)->text(), QStringLiteral("true"));
    QCOMPARE(w.heartbeatValueLabel(5)->text(), QStringLiteral("false"));
    QCOMPARE(w.heartbeatValueLabel(12)->text(), QStringLiteral("true"));

    w.realtimeCheckBox()->setChecked(true);
    QVERIFY(w.monitorTimer()->isActive());
    w.enableCryoCheckBox()->setChecked(true);
    QVERIFY(w.heartbeatTimer()->isActive());

    tr.sentCmds.clear();
    w.unregulatedCheckBox()->setChecked(true);
    QTest::mouseClick(w.applyButton(), Qt::LeftButton);
    QCOMPARE(tr.sentCmds.size(), static_cast<std::size_t>(9u));
    w.close();
    QVERIFY(!w.monitorTimer()->isActive());
    QVERIFY(!w.heartbeatTimer()->isActive());
    QCOMPARE(tr.closeCalls, 1u);
}

void R8UnportedPanelsGuiTest::testDramRgbWidget() {
    GuiMockSmbus bus;
    GuiTestClock clk;
    bus.probes[0xA0u] = R8BusProbeStatus::Hit;
    bus.aura[0xE0u] = true;

    R8DramRgbWidget w(&bus, &clk);
    w.setSuppressDialogs(true);
    w.show();
    QCOMPARE(w.windowTitle(), QStringLiteral("DRAM RGB"));
    const auto pr = w.probeAndPopulate();
    QCOMPARE(pr.error, 0);
    QCOMPARE(w.targetCombo()->count(), 2);
    QCOMPARE(w.targetCombo()->itemText(0), QStringLiteral("Dimm e0"));
    QCOMPARE(w.targetCombo()->itemText(1), QStringLiteral("Synch"));

    w.redSlider()->setValue(0x11);
    w.greenSlider()->setValue(0x22);
    w.blueSlider()->setValue(0x33);
    QVERIFY(w.previewFrame()->styleSheet().contains(QStringLiteral("rgb(17, 34, 51)")));

    bus.lastDataBytes.clear();
    w.modeCombo()->setCurrentIndex(1); // Static
    QTest::mouseClick(w.applyButton(), Qt::LeftButton);
    // Last 24 bytes are 8 LEDs in (R, B, G) order!
    QVERIFY(bus.lastDataBytes.size() >= 24u);
    const std::size_t base = bus.lastDataBytes.size() - 24u;
    QCOMPARE(bus.lastDataBytes[base + 0], static_cast<std::uint8_t>(0x11u));
    QCOMPARE(bus.lastDataBytes[base + 1], static_cast<std::uint8_t>(0x33u));
    QCOMPARE(bus.lastDataBytes[base + 2], static_cast<std::uint8_t>(0x22u));

    // Pulsate starts animation timer; closeEvent stops it cleanly!
    w.modeCombo()->setCurrentIndex(2); // Static Pulsate
    QTest::mouseClick(w.applyButton(), Qt::LeftButton);
    QVERIFY(w.animationTimer()->isActive());
    w.close();
    QVERIFY(!w.animationTimer()->isActive());
    QVERIFY(!w.controller().animationActive());
}

void R8UnportedPanelsGuiTest::testSerialMonWidget() {
    // Empty COM ports safe init
    GuiMockSerial emptyTr;
    R8SerialMonWidget emptyW(&emptyTr);
    emptyW.setSuppressDialogs(true);
    QCOMPARE(emptyW.windowTitle(), QStringLiteral("Serial"));
    QCOMPARE(emptyW.initializeMonitor(), 0);
    QCOMPARE(emptyW.controller().activePortIndex(), static_cast<std::uint8_t>(0xFFu));

    // Connected + Record + SVI empty guard + Slew Rate LE16 @ 440ns + Save Log + clean close
    GuiMockSerial tr;
    tr.ports = {"COM5"};
    tr.rx = {'H', 'I'};
    tr.capture = {0x34u, 0x12u, 0xCDu, 0xABu};
    R8SerialMonWidget w(&tr);
    w.setSuppressDialogs(true);
    w.show();
    QCOMPARE(w.initializeMonitor(), 0);
    w.pollReceiveOnce();
    QCOMPARE(w.textBrowser()->toPlainText(), QStringLiteral("HI"));

    QTest::mouseClick(w.saveLogButton(), Qt::LeftButton);
    QCOMPARE(w.lastDialogMessage(), QStringLiteral("log.txt Saved!"));
    QCOMPARE(w.lastSavedLog(), QStringLiteral("HI"));

    w.modeCombo()->setCurrentIndex(0); // Record
    QTest::mouseClick(w.applyButton(), Qt::LeftButton);
    QCOMPARE(w.lastApplyError(), 0);
    QCOMPARE(w.lastDialogMessage(), QStringLiteral("record.csv Saved!"));

    w.modeCombo()->setCurrentIndex(1); // SVI Decode with empty decode.csv -> safe -ENODATA
    w.setSviDecodeInput(QString());
    QTest::mouseClick(w.applyButton(), Qt::LeftButton);
    QCOMPARE(w.lastApplyError(), -ENODATA);

    w.modeCombo()->setCurrentIndex(2); // Slew Rate -> 2 samples
    QTest::mouseClick(w.applyButton(), Qt::LeftButton);
    QCOMPARE(w.lastApplyError(), 0);
    QCOMPARE(w.lastSlewSampleCount(), static_cast<std::size_t>(2u));

    w.close();
    QVERIFY(!w.rxTimer()->isActive());
    QVERIFY(!w.browseTimer()->isActive());
}

void R8UnportedPanelsGuiTest::testWheaMonitorWidget() {
    GuiMockWhea src;
    R8WheaMonitorWidget w(&src);
    w.show();
    QCOMPARE(w.windowTitle(), QStringLiteral("WHEA Monitor"));

    // Empty log safe (no std::out_of_range)
    const auto r0 = w.pollNow();
    QCOMPARE(QString::fromStdString(r0.status), QStringLiteral("no_boot_event"));
    QVERIFY(w.textBrowser()->toPlainText().contains(QStringLiteral("No WHEA")));

    // Populated log
    src.lines = {
        "<Event><System><EventID>12</EventID><TimeCreated SystemTime='2026-12-25T10:00:00.000Z'/></System></Event>",
        "<Event>Microsoft-Windows-WHEA-Logger SystemTime='2026-12-25T10:01:00.000Z' 'ApicId'>6< Execution ProcessID='42'</Event>"
    };
    const auto r1 = w.pollNow();
    QCOMPARE(r1.totalRecentBootErrors, static_cast<std::size_t>(1u));
    QVERIFY(w.textBrowser()->toPlainText().contains(QStringLiteral("Total WHEA Errors this boot: 1")));

    w.startPolling();
    QVERIFY(w.pollTimer()->isActive());
    w.close();
    QVERIFY(!w.pollTimer()->isActive());
}

void R8UnportedPanelsGuiTest::testForceSensorCompatWidgets() {
    GuiMockEc ec;
    // Legacy 4-zone EC page 3 + page 1 0xA0
    ec.pages[3][0x00] = 0x00; ec.pages[3][0x01] = 0x00;
    ec.pages[3][0x02] = 0x03; ec.pages[3][0x03] = 0x64;
    ec.pages[3][0x0C] = 0x03; ec.pages[3][0x0D] = 0xA2;
    ec.pages[3][0x26] = 0x04; ec.pages[3][0x27] = 0x00;
    ec.pages[1][0xA0] = 1u;

    R8ForceSensorCompatWidget leg(&ec, R8ForceSensorEdition::LegacyLinuxElf);
    leg.show();
    QCOMPARE(leg.windowTitle(), QStringLiteral("Mounting Pressure"));
    QVERIFY(leg.ledModeCombo() != nullptr);
    QCOMPARE(leg.zoneValueLabels().size(), static_cast<std::size_t>(4u));
    QCOMPARE(leg.canvas()->overlayCount(), static_cast<std::size_t>(4u));
    QCOMPARE(leg.pollNow().error, 0);
    QPixmap legPix = leg.grab();
    QVERIFY(!legPix.isNull() && legPix.width() > 0 && legPix.height() > 0);
    leg.close();

    // New 8-zone EC page 2 0x0B..0x12 (NO LED combo, 8-element overlay!)
    for (std::uint8_t i = 0; i < 8u; ++i) ec.pages[2][0x0Bu + i] = static_cast<std::uint8_t>(12u * (i + 1u));
    R8ForceSensorCompatWidget nvl(&ec, R8ForceSensorEdition::LinuxElfR8);
    nvl.show();
    QCOMPARE(nvl.windowTitle(), QStringLiteral("Mount Compass"));
    QVERIFY(nvl.ledModeCombo() == nullptr);
    QCOMPARE(nvl.zoneValueLabels().size(), static_cast<std::size_t>(8u));
    QCOMPARE(nvl.canvas()->overlayCount(), static_cast<std::size_t>(8u));
    QCOMPARE(nvl.pollNow().error, 0);
    QPixmap nvlPix = nvl.grab();
    QVERIFY(!nvlPix.isNull() && nvlPix.width() > 0 && nvlPix.height() > 0);
    nvl.close();
}

void R8UnportedPanelsGuiTest::testAm5TunersWidget() {
    GuiMockEc ec;
    GuiTestClock clk;
    ec.pages[2][0x5Du] = 0x08u;

    R8Am5TunersWidget w(&ec, &clk);
    w.setSuppressDialogs(true);
    w.show();
    QCOMPARE(w.windowTitle(), QStringLiteral("AM5 Tuners"));
    // 3 hidden controls verified!
    QVERIFY(w.flagCheckBox(0)->isHidden());
    QVERIFY(w.flagCheckBox(8)->isHidden());
    QVERIFY(w.flagCheckBox(9)->isHidden());
    QVERIFY(!w.flagCheckBox(10)->isHidden());

    w.fieldLineEdit(0)->setText(QStringLiteral("12"));
    w.fieldLineEdit(8)->setText(QStringLiteral("-9")); // muxed P_25_TEST
    w.flagCheckBox(1)->setChecked(true);               // checkBox side-effect -> 0x59=0x18 & clear 0x5D bit 3
    w.flagCheckBox(10)->setChecked(true);              // Raise RComp inverted -> 0x5D bit 4 = 0
    QTest::mouseClick(w.applyButton(), Qt::LeftButton);
    QCOMPARE(w.lastError(), 0);
    QCOMPARE(w.lastDialogMessage(), QStringLiteral("Applied!"));
    QCOMPARE(ec.pages[2][0x58u], static_cast<std::uint8_t>(0xFEu));
    QCOMPARE(ec.pages[2][0x59u], static_cast<std::uint8_t>(0x18u));
    QCOMPARE(static_cast<std::uint8_t>(ec.pages[2][0x5Du] & 0x18u), static_cast<std::uint8_t>(0x00u));
    QCOMPARE(w.fieldLineEdit(0)->text(), QStringLiteral("12"));
    QCOMPARE(w.fieldLineEdit(8)->text(), QStringLiteral("-9"));
    w.close();
}

void R8UnportedPanelsGuiTest::testAm5VrmModuleBothInstances() {
    GuiMockEc ec;
    GuiTestClock clk;
    ec.setRegByte(0, 0x80u, 0x20u, 0x18u); // unused default
    ec.setRegByte(0, 0x84u, 0x20u, 0x17u); // VCore0 exp -9
    ec.setRegByte(0, 0x90u, 0x20u, 0x16u); // VCore1 exp -10

    ec.setRegWord(0, 0x84u, 0x2Bu, r8Vrm192cEncodeLinear16Mv(800, -9));
    ec.setRegWord(0, 0x84u, 0x24u, r8Vrm192cEncodeLinear16Mv(1450, -9));
    ec.setRegWord(0, 0x84u, 0x33u, r8Vrm192cEncodeFrequencyKhz(600));
    ec.setMfrSub(0, 0x84u, 0x07u, r8Vrm192cEncodeGamerLl(2.5));
    ec.setMfrSub(0, 0x84u, 0x01u, 1u);
    ec.setMfrSub(0, 0x84u, 0x02u, 1u);    // Temp Scale = 1
    ec.setMfrSub(0, 0x84u, 0x05u, 0xA6u); // Slew Up=6, Down=10 (Bug 2 check!)

    R8Am5VrmModuleWidget w0(&ec, &clk, r8Am5VrmVCore0Config());
    w0.setSuppressDialogs(true);
    w0.show();
    QCOMPARE(w0.windowTitle(), QStringLiteral("TR5 VCore0 Tuners"));
    QCOMPARE(w0.initializeAndRefresh().error, 0);
    QCOMPARE(w0.controller().voutExponent(), -9); // Bug 1 fixed!
    QCOMPARE(w0.vcoreSlewUpCombo()->currentIndex(), 6);   // Bug 2 fixed!
    QCOMPARE(w0.vcoreSlewDownCombo()->currentIndex(), 10); // Bug 2 fixed!
    QCOMPARE(w0.vcoreFreqEdit()->text(), QStringLiteral("600"));

    w0.vcoreFreqEdit()->setText(QStringLiteral("700"));
    w0.vcoreSlewUpCombo()->setCurrentIndex(4);
    w0.vcoreSlewDownCombo()->setCurrentIndex(3);
    QTest::mouseClick(w0.vcoreApplyButton(), Qt::LeftButton);
    QCOMPARE(w0.lastError(), 0);
    QCOMPARE(w0.lastDialogMessage(), QStringLiteral("Applied!"));
    QCOMPARE(w0.vcoreFreqEdit()->text(), QStringLiteral("700"));
    QCOMPARE(w0.vcoreSlewUpCombo()->currentIndex(), 4);
    QCOMPARE(w0.vcoreSlewDownCombo()->currentIndex(), 3);
    w0.close();

    // Second instance: "TR5 VCore1 Tuners" @ 0x90
    R8Am5VrmModuleWidget w1(&ec, &clk, r8Am5VrmVCore1Config());
    w1.setSuppressDialogs(true);
    w1.show();
    QCOMPARE(w1.windowTitle(), QStringLiteral("TR5 VCore1 Tuners"));
    QCOMPARE(w1.initializeAndRefresh().error, 0);
    QCOMPARE(w1.controller().voutExponent(), -10);
    QCOMPARE(ec.stops, ec.starts);
    w1.close();
}

QTEST_MAIN(R8UnportedPanelsGuiTest)
#include "r8_unported_panels_gui_test.moc"
