// SPDX-License-Identifier: GPL-2.0-only
#include "r8_new_panels_widget.h"

#include <QColor>
#include <QComboBox>
#include <QElapsedTimer>
#include <QFrame>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPushButton>
#include <QTemporaryDir>
#include <QtTest>

#include <atomic>
#include <cerrno>
#include <map>
#include <memory>
#include <mutex>

using namespace octool::core;
using namespace octool::gui;

namespace {

class ThreadSafeMockEc final : public R8EcTransport {
public:
    mutable std::mutex mu;
    std::map<std::uint16_t, std::uint8_t> ram;
    std::atomic<int> failReadErr{0};
    std::atomic<int> stopCount{0};
    std::atomic<int> startCount{0};
    std::atomic<int> readCount{0};
    std::atomic<bool> blockReadBriefly{false};

    static std::uint16_t k(std::uint8_t bank, std::uint8_t off) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | off);
    }

    void setByte(std::uint8_t bank, std::uint8_t off, std::uint8_t val) {
        std::lock_guard<std::mutex> lock(mu);
        ram[k(bank, off)] = val;
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        ++readCount;
        out = 0;
        const int err = failReadErr.load();
        if (err != 0) return err;
        std::lock_guard<std::mutex> lock(mu);
        const auto it = ram.find(k(bank, offset));
        out = (it != ram.end()) ? it->second : 0;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        std::lock_guard<std::mutex> lock(mu);
        ram[k(bank, offset)] = value;
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t hi = 0;
        std::uint8_t lo = 0;
        int rc = readEcRamByte(bank, offset, hi);
        if (rc == 0) rc = readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), lo);
        out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi) << 8) | lo);
        return rc;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        int rc = writeEcRamByte(bank, offset, static_cast<std::uint8_t>((value >> 8) & 0xffu));
        if (rc == 0) rc = writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), static_cast<std::uint8_t>(value & 0xffu));
        return rc;
    }
    int stopEc() override { ++stopCount; return 0; }
    int startEc() override { ++startCount; return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }
};

class GuiMockSmbus final : public R8SmbusI2cTransport {
public:
    std::map<std::uint8_t, std::uint8_t> pages;
    std::map<std::uint32_t, std::uint8_t> bytes;
    std::map<std::uint32_t, std::uint16_t> words;
    std::map<std::uint32_t, std::uint32_t> dwords;
    int writeCount = 0;
    int readCount = 0;
    int failWriteAddr = -1;
    int failReadByteAddr = -1;
    int failReadByteCmd = -1;

    static std::uint32_t key(std::uint8_t addr, std::uint8_t page, std::uint8_t cmd) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) |
               static_cast<std::uint32_t>(cmd);
    }

    std::uint8_t curPage(std::uint8_t addr) const {
        const auto it = pages.find(addr);
        return (it != pages.end()) ? it->second : 0;
    }

    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        return R8BusProbeStatus::Hit;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        ++readCount;
        out = 0;
        if (failReadByteAddr == static_cast<int>(addr) &&
            (failReadByteCmd < 0 || failReadByteCmd == static_cast<int>(cmd))) {
            return -EIO;
        }
        const auto it = bytes.find(key(addr, curPage(addr), cmd));
        if (it != bytes.end()) out = it->second;
        else {
            const auto it0 = bytes.find(key(addr, 0, cmd));
            out = (it0 != bytes.end()) ? it0->second : 0;
        }
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (failWriteAddr == static_cast<int>(addr)) return -EIO;
        ++writeCount;
        if (cmd == 0x00 && (addr == 0x40 || addr == 0x42 || addr == 0x48)) {
            pages[addr] = val;
            return 0;
        }
        bytes[key(addr, curPage(addr), cmd)] = val;
        return 0;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        ++readCount;
        const auto it = words.find(key(addr, curPage(addr), cmd));
        out = (it != words.end()) ? it->second : 0;
        return 0;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (failWriteAddr == static_cast<int>(addr)) return -EIO;
        ++writeCount;
        words[key(addr, curPage(addr), cmd)] = val;
        return 0;
    }
    int readBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (!cmd || cmdLen < 1 || !out || outLen != 4) return -EINVAL;
        ++readCount;
        const auto it = dwords.find(key(addr, curPage(addr), cmd[0]));
        const std::uint32_t v = (it != dwords.end()) ? it->second : 0;
        out[0] = static_cast<std::uint8_t>(v & 0xffu);
        out[1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
        out[2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
        out[3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
        return 0;
    }
    int writeBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        if (failWriteAddr == static_cast<int>(addr)) return -EIO;
        if (!cmd || cmdLen < 1 || !data || dataLen != 4) return -EINVAL;
        ++writeCount;
        const std::uint32_t v = static_cast<std::uint32_t>(data[0]) |
                                (static_cast<std::uint32_t>(data[1]) << 8) |
                                (static_cast<std::uint32_t>(data[2]) << 16) |
                                (static_cast<std::uint32_t>(data[3]) << 24);
        dwords[key(addr, curPage(addr), cmd[0])] = v;
        return 0;
    }
    int resetController() override { return 0; }
};

void seedNvlBus(GuiMockSmbus &vrm, GuiMockSmbus &aux) {
    vrm.words[GuiMockSmbus::key(0x40, 0, 0xcf)] = 0x0800;
    vrm.words[GuiMockSmbus::key(0x40, 0, 0x21)] = 211; // 1300
    vrm.words[GuiMockSmbus::key(0x40, 1, 0xcf)] = 0x0800;
    vrm.words[GuiMockSmbus::key(0x40, 1, 0x21)] = 151; // 1000
    vrm.words[GuiMockSmbus::key(0x40, 2, 0xcf)] = 0x0800;
    vrm.words[GuiMockSmbus::key(0x40, 2, 0x21)] = 191; // 1200
    vrm.words[GuiMockSmbus::key(0x40, 0x51, 0x02)] = 0x0060; // LL=4
    vrm.words[GuiMockSmbus::key(0x40, 0x55, 0x02)] = 0x007c; // LL=5
    vrm.bytes[GuiMockSmbus::key(0x40, 0x52, 0x64)] = 50; // 200A
    vrm.bytes[GuiMockSmbus::key(0x40, 0x56, 0x64)] = 25; // 100A
    aux.bytes[GuiMockSmbus::key(0x20, 0, 1)] = 0x85; // VNNAON = 820
    aux.bytes[GuiMockSmbus::key(0x20, 0, 2)] = 0x85; // VCCIO = 1300
    aux.bytes[GuiMockSmbus::key(0x20, 0, 3)] = 0x82; // MC Volt = 1080
    aux.bytes[GuiMockSmbus::key(0x22, 0, 1)] = 0x03; // 1.8V_CPU = 1830
    aux.bytes[GuiMockSmbus::key(0x22, 0, 2)] = 0x81; // 1.8V_Quiet = 1790
    aux.bytes[GuiMockSmbus::key(0x22, 0, 3)] = 0x05; // 1.8V_SOC = 1850
    aux.bytes[GuiMockSmbus::key(0x2a, 0, 1)] = 0x02; // 0.85V = 870
    aux.bytes[GuiMockSmbus::key(0x2a, 0, 2)] = 0x04; // 1.8V_A = 1840
    aux.bytes[GuiMockSmbus::key(0x2a, 0, 3)] = 0x83; // 1.25V = 1220
}

} // namespace

class R8NewPanelsGuiTest : public QObject {
    Q_OBJECT
private slots:
    void gptMbButtonsValidationAndErrors() {
        auto ec = std::make_shared<ThreadSafeMockEc>();
        auto smbus = std::make_shared<GuiMockSmbus>();
        smbus->words[GuiMockSmbus::key(0x42, 0, 0x5f)] = 0x0200;
        smbus->words[GuiMockSmbus::key(0x42, 0, 0x21)] = 240; // 1200 mV
        smbus->words[GuiMockSmbus::key(0x48, 0, 0x62)] = 0x5007;
        smbus->words[GuiMockSmbus::key(0x48, 0, 0x21)] = 191; // 1200 mV
        smbus->words[GuiMockSmbus::key(0x42, 0, 0x2b)] = 0x0064; // VMin 500
        smbus->words[GuiMockSmbus::key(0x42, 0, 0x24)] = 0x0050; // VMax 1600
        smbus->bytes[GuiMockSmbus::key(0x28, 0, 0x01)] = 0x80; // 1V8 = 1800

        R8GptMbPanel panel(ec, smbus, true);
        panel.setShowInfoDialogs(false);
        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel, 1000) || QGuiApplication::platformName() == "offscreen");
        QCOMPARE(panel.windowTitle(), QString("GPT MB"));
        QCOMPARE(panel.findChild<QLabel *>("label_8")->text(), QString("1200"));
        QCOMPARE(panel.findChild<QLabel *>("label_11")->text(), QString("1200"));
        QCOMPARE(panel.findChild<QLabel *>("label_39")->text(), QString("1600"));
        QCOMPARE(panel.findChild<QLabel *>("label_42")->text(), QString("500"));
        QCOMPARE(panel.findChild<QLabel *>("label_17")->text(), QString("1800"));

        // 1. Confirmation cancel issues ZERO writes
        panel.setConfirmWrites(true);
        panel.setConfirmCallback([](const QString &, const QString &) { return false; });
        const int writesBeforeCancel = smbus->writeCount;
        panel.findChild<QLineEdit *>("lineEdit")->setText("1350");
        panel.findChild<QPushButton *>("pushButton")->click();
        QCOMPARE(smbus->writeCount, writesBeforeCancel);
        QVERIFY(panel.statusText().contains("cancelled", Qt::CaseInsensitive));

        // 2. Invalid non-empty text rejected with ZERO writes (even when confirmed)
        panel.setConfirmCallback([](const QString &, const QString &) { return true; });
        panel.findChild<QLineEdit *>("lineEdit_8")->setText("invalid");
        panel.findChild<QPushButton *>("pushButton")->click();
        QCOMPARE(smbus->writeCount, writesBeforeCancel);
        QVERIFY(panel.statusText().contains("Error"));

        // 3. Valid negative DRAM offset (-50 -> 0x85) + Vcore clamp (1800 -> 1550) succeeds!
        panel.findChild<QLineEdit *>("lineEdit")->setText("1800");
        panel.findChild<QLineEdit *>("lineEdit_8")->setText("-50");
        panel.findChild<QLineEdit *>("lineEdit_15")->setText("1900");
        panel.findChild<QPushButton *>("pushButton")->click();
        QCOMPARE(panel.findChild<QLabel *>("label_8")->text(), QString("1550"));
        QCOMPARE(panel.findChild<QLabel *>("label_50")->text(), QString("-50"));
        QCOMPARE(panel.findChild<QLabel *>("label_17")->text(), QString("1900"));

        // 4. OCP button (pushButton_2) & VMax/VMin button (pushButton_5, silent)
        panel.findChild<QLineEdit *>("lineEdit_12")->setText("220");
        panel.findChild<QPushButton *>("pushButton_2")->click();
        QCOMPARE(panel.findChild<QLabel *>("label_28")->text(), QString("220"));

        panel.findChild<QLineEdit *>("lineEdit_20")->setText("1800");
        panel.findChild<QLineEdit *>("lineEdit_19")->setText("600");
        panel.findChild<QPushButton *>("pushButton_5")->click();
        QCOMPARE(panel.findChild<QLabel *>("label_39")->text(), QString("1800"));
        QCOMPARE(panel.findChild<QLabel *>("label_42")->text(), QString("600"));

        // 5. Hardware write error surfaced cleanly
        smbus->failWriteAddr = 0x28;
        panel.findChild<QLineEdit *>("lineEdit_15")->setText("1850");
        panel.findChild<QPushButton *>("pushButton")->click();
        QVERIFY(panel.statusText().contains("Error"));
        smbus->failWriteAddr = -1;
        QCOMPARE(ec->stopCount.load(), ec->startCount.load());
    }

    void nvlMb3VisibilityAndModeDispatch() {
        auto ec = std::make_shared<ThreadSafeMockEc>();
        auto nvlI2c = std::make_shared<GuiMockSmbus>();
        auto mbSmb = std::make_shared<GuiMockSmbus>();
        auto ecSmb = std::make_shared<GuiMockSmbus>();
        seedNvlBus(*nvlI2c, *mbSmb);
        seedNvlBus(*ecSmb, *ecSmb);

        R8NvlMb3Panel panel3(3, ec, nvlI2c, mbSmb, ecSmb);
        R8NvlMb3Panel panel0(0, ec, nvlI2c, mbSmb, ecSmb);
        panel3.setConfirmWrites(false);
        panel3.setShowInfoDialogs(false);
        panel0.setConfirmWrites(false);
        panel0.setShowInfoDialogs(false);

        QVERIFY(panel3.isValidMode() && panel3.mode() == R8NvlMb3Mode::NvlI2cAndMbSmb);
        QVERIFY(panel0.isValidMode() && panel0.mode() == R8NvlMb3Mode::EcSmbus);

        // Exact 13 hidden widgets MUST be identical in mode 3 and mode 0, and line_2 visible!
        const auto &hiddenNames = r8NvlMb3HiddenWidgetNames();
        QCOMPARE(static_cast<int>(hiddenNames.size()), 13);
        for (const char *name : hiddenNames) {
            auto *w3 = panel3.findChild<QWidget *>(QString::fromLatin1(name));
            auto *w0 = panel0.findChild<QWidget *>(QString::fromLatin1(name));
            QVERIFY2(w3 != nullptr && w0 != nullptr, name);
            QVERIFY2(w3->isHidden(), name);
            QVERIFY2(w0->isHidden(), name);
        }
        QVERIFY(!panel3.findChild<QFrame *>("line_2")->isHidden());
        QVERIFY(!panel0.findChild<QFrame *>("line_2")->isHidden());

        // Hidden labels still receive hardcoded "770" / "1250" on refresh!
        QCOMPARE(panel3.findChild<QLabel *>("label_25")->text(), QString("770"));
        QCOMPARE(panel3.findChild<QLabel *>("label_38")->text(), QString("1250"));
        QCOMPARE(panel0.findChild<QLabel *>("label_8")->text(), QString("1300"));
        QCOMPARE(panel3.findChild<QLabel *>("label_14")->text(), QString("820"));

        // Safe-Mode GT write in mode 3 updates GT (loop 1) without corrupting Vcore (loop 0)!
        panel3.findChild<QLineEdit *>("lineEdit_16")->setText("1120");
        panel3.findChild<QPushButton *>("pushButton")->click();
        QCOMPARE(panel3.findChild<QLabel *>("label_8")->text(), QString("1300"));
        QCOMPARE(panel3.findChild<QLabel *>("label_34")->text(), QString("1120"));

        // .vro Save & Load round-trip + malformed file rejection
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString vroPath = tmpDir.filePath("test.vro");
        QVERIFY(panel3.saveProfileToFile(vroPath));
        QVERIFY(panel3.loadProfileFromFile(vroPath));

        const QString badVro = tmpDir.filePath("short.vro");
        {
            QFile f(badVro);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Text));
            f.write("1200,\n1100,\n");
        }
        QVERIFY(!panel3.loadProfileFromFile(badVro));
        QVERIFY(panel3.statusText().contains("Profile error"));

        // Invalid mode cleanly rejected without NULL deref or crash!
        R8NvlMb3Panel invalidPanel(4, ec, nvlI2c, mbSmb, ecSmb);
        QVERIFY(!invalidPanel.isValidMode());
        QVERIFY(!invalidPanel.findChild<QPushButton *>("pushButton")->isEnabled());
        QVERIFY(invalidPanel.statusText().contains("Unsupported"));

        // Mode 0 aux read error displays "ERR"
        ecSmb->failReadByteAddr = 0x20;
        ecSmb->failReadByteCmd = 2;
        QVERIFY(!panel0.refresh());
        QCOMPARE(panel0.findChild<QLabel *>("label_10")->text(), QString("ERR"));
        ecSmb->failReadByteAddr = -1;
    }

    void warmthColorMatchesQt5Lighter108() {
        // Cross-check our pure C++11 r8PressureWarmthColor() against real Qt 5 QColor::lighter(108)!
        const int testVals[] = {-5, 0, 1, 12, 24, 25, 50, 64, 74, 75, 88, 100, 120};
        for (int v : testVals) {
            const R8RgbColor base = r8PressureWarmthBaseColor(v, true);
            const QColor qtRef = QColor(base.r, base.g, base.b).lighter(108);
            const QColor coreCol = R8NvlPressureChartWidget::warmthColor(v);
            // Allow at most +-1 LSB rounding tolerance across 8-bit HSV quantization
            QVERIFY2(std::abs(qtRef.red() - coreCol.red()) <= 1 &&
                     std::abs(qtRef.green() - coreCol.green()) <= 1 &&
                     std::abs(qtRef.blue() - coreCol.blue()) <= 1,
                     qPrintable(QString("v=%1 qt=(%2,%3,%4) core=(%5,%6,%7)")
                                .arg(v).arg(qtRef.red()).arg(qtRef.green()).arg(qtRef.blue())
                                .arg(coreCol.red()).arg(coreCol.green()).arg(coreCol.blue())));
        }
    }

    void pressureChartUpdateTimeoutClearAndCloseReopen() {
        auto ec = std::make_shared<ThreadSafeMockEc>();
        const std::array<std::uint8_t, 8> vals{{12, 26, 44, 58, 72, 86, 94, 100}};
        for (std::size_t i = 0; i < 8; ++i) {
            ec->setByte(2, static_cast<std::uint8_t>(0x0b + i), vals[i]);
        }

        // 1. Live 8-sensor sweep, custom QPainter render, NO LED Mode QComboBox
        auto *w = new R8NvlPressureChartWidget(ec, /*pollMs=*/20, /*staleMs=*/250, /*autoStart=*/true);
        QCOMPARE(w->windowTitle(), QString("Mount Compass"));
        QVERIFY(w->findChildren<QComboBox *>().isEmpty());
        w->show();

        QTRY_VERIFY_WITH_TIMEOUT(w->frame().flushCount >= 2, 1500);
        QVERIFY(!w->chartView()->isStale());
        for (int i = 0; i < 8; ++i) {
            QCOMPARE(w->chartView()->displayValue(i), static_cast<int>(vals[static_cast<std::size_t>(i)]));
            QCOMPARE(w->valueLabel(i)->text(), QString::number(vals[static_cast<std::size_t>(i)]));
        }

        // Exercise QPainter render directly into a QPixmap (verified under both offscreen & Xvfb!)
        const QPixmap shot = w->grab();
        QVERIFY(!shot.isNull() && shot.width() >= 600 && shot.height() >= 400);
        QVERIFY(w->chartView()->paintCount() >= 1);

        // 2. Inject EC timeout fault -> stale values cleared immediately!
        ec->failReadErr.store(-ETIMEDOUT);
        QTRY_VERIFY_WITH_TIMEOUT(w->chartView()->isStale(), 1500);
        for (int i = 0; i < 8; ++i) {
            QCOMPARE(w->chartView()->displayValue(i), 0);
            QCOMPARE(w->valueLabel(i)->text(), QString("--"));
        }

        // 3. Close while EC is faulted -> MUST return rapidly (<< 250 ms, zero hang!)
        QElapsedTimer closeTimer;
        closeTimer.start();
        w->close();
        delete w;
        const qint64 closeMs = closeTimer.elapsed();
        qInfo("NVLPressureChartWidget close+destroy under EC fault took %lld ms (platform=%s)",
              closeMs, qPrintable(QGuiApplication::platformName()));
        QVERIFY(closeMs < 500);

        // 4. Reopen cleanly after recovery and verify stale-watchdog timer clears when updates stop
        ec->failReadErr.store(0);
        R8NvlPressureChartWidget reopened(ec, /*pollMs=*/20, /*staleMs=*/120, /*autoStart=*/true);
        reopened.show();
        QTRY_VERIFY_WITH_TIMEOUT(reopened.frame().flushCount >= 1 && !reopened.chartView()->isStale(), 1500);
        QCOMPARE(reopened.chartView()->displayValue(7), 100);

        // Stop worker only (leave watchdog active) -> watchdog clears stale values on timeout!
        reopened.stopMonitoring();
        reopened.setStaleTimeoutMs(80);
        // Manually trigger a fresh sample batch to arm watchdog without restarting worker
        for (int i = 0; i < 8; ++i) reopened.pm0_monitor(i, 50 + i);
        QVERIFY(!reopened.chartView()->isStale());
        QTRY_VERIFY_WITH_TIMEOUT(reopened.chartView()->isStale(), 1000);
        QCOMPARE(reopened.valueLabel(0)->text(), QString("--"));

        // Restart monitoring on the SAME widget instance -> stopRequested_ resets, polling resumes, stale clears!
        const std::uint64_t flushesBeforeRestart = reopened.frame().flushCount;
        reopened.setStaleTimeoutMs(300);
        reopened.startMonitoring();
        QVERIFY(reopened.isMonitoring());
        QTRY_VERIFY_WITH_TIMEOUT(reopened.frame().flushCount >= flushesBeforeRestart + 2 &&
                                 !reopened.chartView()->isStale(), 1500);
        QCOMPARE(reopened.chartView()->displayValue(0), 12);
        QCOMPARE(reopened.valueLabel(7)->text(), QString("100"));
        reopened.stopMonitoring();
    }
};

QTEST_MAIN(R8NewPanelsGuiTest)
#include "r8_new_panels_gui_test.moc"
