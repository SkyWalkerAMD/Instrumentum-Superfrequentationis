// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d12_db_bt_widget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFile>
#include <QGuiApplication>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest/QtTest>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

class GuiTestClock final : public R8Clock {
public:
    GuiTestClock() : now_(0u), delayCalls_(0u) {}
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        ++delayCalls_;
        return 0;
    }

    std::uint64_t now_;
    unsigned delayCalls_;
};

class GuiMockLowLevelBus final : public R8LowLevelBus {
public:
    struct MsrWriteRec {
        unsigned cpu;
        std::uint32_t reg;
        std::uint64_t value;
    };

    GuiMockLowLevelBus()
        : domain0_(0x11223344u),
          domain5_(0x55667788u),
          domain2_(0x99aabbccu),
          misc18_(0x00000003u),
          lastMailboxRead_(0u),
          readCalls_(0u) {}

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { out = 0u; return -ENOTSUP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { return -ENOTSUP; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { out = 0u; return -ENOTSUP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { return -ENOTSUP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { out = 0ULL; return -ENOTSUP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { return -ENOTSUP; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        out = 0u;
        return -ENOTSUP;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        return -ENOTSUP;
    }
    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        ++readCalls_;
        if (reg == 0x150u) {
            out = lastMailboxRead_;
            return 0;
        }
        if (reg == 0x198u) {
            // VID ~ 1200 mV (9830 / 8192 * 1000 = 1199 mV)
            out = (9830ULL << 32u);
            return 0;
        }
        out = 0ULL;
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        MsrWriteRec r;
        r.cpu = cpu;
        r.reg = reg;
        r.value = value;
        msrWrites_.push_back(r);
        if (reg == 0x150u) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(value >> 32u);
            const std::uint32_t dat = static_cast<std::uint32_t>(value & 0xffffffffu);
            if (cmd == 0x80000010u) lastMailboxRead_ = domain0_;
            else if (cmd == 0x80000011u) domain0_ = dat;
            else if (cmd == 0x80000510u) lastMailboxRead_ = domain5_;
            else if (cmd == 0x80000511u) domain5_ = dat;
            else if (cmd == 0x80000210u) lastMailboxRead_ = domain2_;
            else if (cmd == 0x80000211u) domain2_ = dat;
            else if (cmd == 0x80000018u) lastMailboxRead_ = misc18_;
            else if (cmd == 0x80000019u) misc18_ = dat;
        }
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++cpuidCalls_;
        CpuIdReply r;
        if (cpuVendorMode_ == 1 && leaf == 0u) {
            r.error = 0;
            r.words[0] = 0x10u;
            r.words[1] = 0x68747541u; // "Auth"
            r.words[2] = 0x444d4163u; // "cAMD"
            r.words[3] = 0x69746e65u; // "enti"
            return r;
        }
        if (cpuVendorMode_ == 2 && leaf == 0u) {
            r.error = 0;
            r.words[0] = 0x10u;
            r.words[1] = 0x756e6547u; // "Genu"
            r.words[2] = 0x6c65746eu; // "ntel"
            r.words[3] = 0x49656e69u; // "ineI"
            return r;
        }
        r.error = -ENOTSUP;
        return r;
    }
    R8Clock &clock() override { return clock_; }

    GuiTestClock clock_;
    int cpuVendorMode_ = 0; // 0: -ENOTSUP, 1: AuthenticAMD, 2: GenuineIntel
    unsigned cpuidCalls_ = 0u;
    std::uint32_t domain0_;
    std::uint32_t domain5_;
    std::uint32_t domain2_;
    std::uint32_t misc18_;
    std::uint32_t lastMailboxRead_;
    unsigned readCalls_;
    std::vector<MsrWriteRec> msrWrites_;
};

class GuiMockEc final : public R8EcTransport {
public:
    GuiMockEc() : readCalls_(0u), writeCalls_(0u), failReadErr_(0) {}

    void setByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) {
        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8u) | offset);
        ram_[k] = value;
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        ++readCalls_;
        out = 0u;
        if (failReadErr_ != 0) return failReadErr_;
        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8u) | offset);
        const std::map<std::uint16_t, std::uint8_t>::const_iterator it = ram_.find(k);
        out = (it != ram_.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ++writeCalls_;
        setByte(bank, offset, value);
        return 0;
    }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0u; return 0; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return 0; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }

    unsigned readCalls_;
    unsigned writeCalls_;
    int failReadErr_;
    std::map<std::uint16_t, std::uint8_t> ram_;
};

class GuiScriptedSampler final : public R8SampleSource {
public:
    GuiScriptedSampler(int vid, int curr)
        : vid_(vid), curr_(curr), vidCalls_(0u), currCalls_(0u) {}

    int sampleVidMv(unsigned idx, int &vidMvOut) override {
        ++vidCalls_;
        vidMvOut = vid_ + static_cast<int>(idx % 3u) - 1;
        return 0;
    }
    int sampleCurrentA(unsigned idx, int &currentAOut) override {
        ++currCalls_;
        currentAOut = curr_ + static_cast<int>(idx % 3u) - 1;
        return 0;
    }

    int vid_;
    int curr_;
    unsigned vidCalls_;
    unsigned currCalls_;
};

class GuiMockBtTransport final : public R8BluetoothTransport {
public:
    struct WriteRec {
        std::uint32_t sessionId;
        std::vector<std::uint8_t> bytes;
    };

    GuiMockBtTransport()
        : listCalls_(0u),
          startServerCalls_(0u),
          stopServerCalls_(0u),
          startDiscoveryCalls_(0u),
          stopDiscoveryCalls_(0u),
          connectCalls_(0u),
          nextSessionId_(0u) {}

    std::vector<R8BtAdapterInfo> listLocalAdapters() override {
        ++listCalls_;
        return adapters_;
    }
    int setDiscoverable(const std::string &addr, bool enable) override {
        discoverableCalls_.push_back(std::make_pair(addr, enable));
        return 0;
    }
    int startRfcommServer(const std::string &addr, const R8BtSdpRecord &sdp) override {
        ++startServerCalls_;
        lastServerAddr_ = addr;
        lastSdp_ = sdp;
        return 0;
    }
    void stopRfcommServer() override {
        ++stopServerCalls_;
    }
    int startDiscovery(const std::string &localAddr, const std::string &uuidFilter) override {
        ++startDiscoveryCalls_;
        lastDiscoveryAddr_ = localAddr;
        lastDiscoveryUuid_ = uuidFilter;
        return 0;
    }
    void stopDiscovery() override {
        ++stopDiscoveryCalls_;
    }
    int connectClient(const R8BtServiceRecord &svc, std::uint32_t &sessionIdOut) override {
        ++connectCalls_;
        lastConnectedService_ = svc;
        sessionIdOut = ++nextSessionId_;
        return 0;
    }
    void disconnectClient(std::uint32_t sessionId) override {
        disconnectedIds_.push_back(sessionId);
    }
    int writeFrame(std::uint32_t sessionId,
                   const std::uint8_t *data,
                   std::size_t len) override {
        WriteRec rec;
        rec.sessionId = sessionId;
        if (data && len > 0u) {
            rec.bytes.assign(data, data + len);
        }
        writes_.push_back(rec);
        return 0;
    }

    std::vector<R8BtAdapterInfo> adapters_;
    unsigned listCalls_;
    unsigned startServerCalls_;
    unsigned stopServerCalls_;
    unsigned startDiscoveryCalls_;
    unsigned stopDiscoveryCalls_;
    unsigned connectCalls_;
    std::uint32_t nextSessionId_;
    std::string lastServerAddr_;
    R8BtSdpRecord lastSdp_;
    std::string lastDiscoveryAddr_;
    std::string lastDiscoveryUuid_;
    R8BtServiceRecord lastConnectedService_;
    std::vector<std::pair<std::string, bool>> discoverableCalls_;
    std::vector<std::uint32_t> disconnectedIds_;
    std::vector<WriteRec> writes_;
};

R9PanelLiveContext makeMockContext(std::shared_ptr<GuiMockLowLevelBus> bus,
                                   std::shared_ptr<GuiMockEc> ec,
                                   std::shared_ptr<GuiMockBtTransport> bt,
                                   std::shared_ptr<GuiTestClock> clk) {
    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.lowLevel = bus;
    ctx.transports.ec = ec;
    ctx.transports.bluetooth = bt;
    ctx.transports.clock = clk;
    return ctx;
}

} // namespace

class R9D12GuiTest : public QObject {
    Q_OBJECT
private slots:
    void catalogParityAndZeroConstructorIo() {
        const R9ParityEntry *dbEntry = findR9ParityByFeatureId("r9.d12.db_query");
        const R9ParityEntry *btEntry = findR9ParityByFeatureId("r9.d12.bt_remote");
        QVERIFY(dbEntry != nullptr);
        QVERIFY(btEntry != nullptr);
        QCOMPARE(QString::fromStdString(dbEntry->guiObjectName), QStringLiteral("r9D12DbQueryPanel"));
        QCOMPARE(QString::fromStdString(btEntry->guiObjectName), QStringLiteral("r9D12BtRemotePanel"));
        QCOMPARE(QString::fromStdString(dbEntry->cliCommand), QStringLiteral("r9-db-query"));
        QCOMPARE(QString::fromStdString(btEntry->cliCommand), QStringLiteral("r9-bt-remote"));

        auto bus = std::make_shared<GuiMockLowLevelBus>();
        auto ec = std::make_shared<GuiMockEc>();
        auto bt = std::make_shared<GuiMockBtTransport>();
        auto clk = std::make_shared<GuiTestClock>();
        auto sampler = std::make_shared<GuiScriptedSampler>(1180, 110);

        const R9PanelLiveContext ctx = makeMockContext(bus, ec, bt, clk);

        R9D12DbQueryPanel dbPanel(ctx);
        dbPanel.setSampleSource(sampler);
        R9D12BtRemotePanel btPanel(ctx);

        QCOMPARE(dbPanel.objectName(), QStringLiteral("r9D12DbQueryPanel"));
        QCOMPARE(btPanel.objectName(), QStringLiteral("r9D12BtRemotePanel"));
        QVERIFY(findR9ParityByGuiObject(dbPanel.objectName().toStdString()) == dbEntry);
        QVERIFY(findR9ParityByGuiObject(btPanel.objectName().toStdString()) == btEntry);

        // Strict zero-I/O & zero-timer-start invariant in constructors!
        QCOMPARE(bus->readCalls_, 0u);
        QCOMPARE(static_cast<unsigned>(bus->msrWrites_.size()), 0u);
        QCOMPARE(ec->readCalls_, 0u);
        QCOMPARE(ec->writeCalls_, 0u);
        QCOMPARE(sampler->vidCalls_, 0u);
        QCOMPARE(sampler->currCalls_, 0u);
        QCOMPARE(bt->listCalls_, 0u);
        QCOMPARE(bt->startServerCalls_, 0u);
        QCOMPARE(bt->startDiscoveryCalls_, 0u);
        QCOMPARE(bt->connectCalls_, 0u);
        QVERIFY(!btPanel.isAutoPollRunning());
        QVERIFY(!dbPanel.isLiveHardwareMode());

        // Convenience tab-mount helper mounts both D12 panels cleanly.
        QTabWidget tabs;
        addR9D12Tabs(&tabs, ctx);
        QCOMPARE(tabs.count(), 2);
        QCOMPARE(tabs.widget(0)->objectName(), QStringLiteral("r9D12DbQueryPanel"));
        QCOMPARE(tabs.widget(1)->objectName(), QStringLiteral("r9D12BtRemotePanel"));
    }

    void dbQueryDieSenseAndEffEvalParity() {
        R9PanelLiveContext ctx;
        ctx.suppressDialogs = true;
        R9D12DbQueryPanel panel(ctx);
        panel.resize(960, 720);
        panel.show();
        QVERIFY(QGuiApplication::platformName() == QStringLiteral("offscreen") ||
                QTest::qWaitForWindowExposed(&panel, 1000));

        // 1. DieSense empty defaults (Branch 2, Safe poly4 vs Replay halving witness S08-B2)
        panel.findChild<QLineEdit *>(QStringLiteral("r9D12DieSenseFreqEdit"))->clear();
        panel.findChild<QLineEdit *>(QStringLiteral("r9D12DieSenseVidEdit"))->clear();
        const R84DieSenseResult dsSafe = panel.runDieSensePredict();
        QCOMPARE(dsSafe.status.error, 0);
        QCOMPARE(dsSafe.branchTaken, 2);
        QVERIFY(!dsSafe.legacyEmptyC2HalvingWitnessed);
        QVERIFY(panel.curveWidget()->seriesCount() == 2);

        // Render curve widget via QPainter into QPixmap
        const QPixmap shot = panel.curveWidget()->grab();
        QVERIFY(!shot.isNull());
        QVERIFY(panel.curveWidget()->paintCount() >= 1u);

        // Switch policy to FaithfulElfReplay -> S08-B2 halving witnessed
        auto *policyCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D12DbPolicyCombo"));
        QVERIFY(policyCombo != nullptr);
        policyCombo->setCurrentIndex(1);
        const R84DieSenseResult dsReplay = panel.runDieSensePredict();
        QCOMPARE(dsReplay.status.error, 0);
        QVERIFY(dsReplay.legacyEmptyC2HalvingWitnessed);
        QVERIFY(dsSafe.predictedCurrentA > dsReplay.predictedCurrentA);
        policyCombo->setCurrentIndex(0);

        // DieSense sweep populates 19 frequency rows (3800..5600 MHz)
        QCOMPARE(panel.runDieSenseSweep(), 0);
        QCOMPARE(panel.resultsTable()->rowCount(), 19);

        // Invalid DieSense input cleanly rejected
        panel.findChild<QLineEdit *>(QStringLiteral("r9D12DieSenseFreqEdit"))->setText(QStringLiteral("bad"));
        QCOMPARE(panel.runDieSensePredict().status.error, -EINVAL);

        // 2. Eff Eval: Cinebench R15 (score-based) + SuperPi 1M (time-based) + AMD no-op + S08-B3 zero-freq guard
        auto *benchCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D12EffBenchCombo"));
        auto *vendorCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D12EffVendorCombo"));
        auto *effFreq = panel.findChild<QLineEdit *>(QStringLiteral("r9D12EffFreqEdit"));
        auto *effScore = panel.findChild<QLineEdit *>(QStringLiteral("r9D12EffScoreEdit"));
        auto *effSec = panel.findChild<QLineEdit *>(QStringLiteral("r9D12EffSecondsEdit"));

        benchCombo->setCurrentIndex(static_cast<int>(R84EffBenchmark::CinebenchR15));
        vendorCombo->setCurrentIndex(0);
        effFreq->setText(QStringLiteral("5000"));
        effScore->setText(QStringLiteral("2300"));
        const R84EffResult r15 = panel.runEffEval();
        QCOMPARE(r15.status.error, 0);
        QVERIFY(r15.computed);
        QVERIFY(r15.efficiency > 0.85 && r15.efficiency < 1.15);

        benchCombo->setCurrentIndex(static_cast<int>(R84EffBenchmark::SuperPi1M));
        QVERIFY(!effScore->isEnabled());
        QVERIFY(effSec->isEnabled());
        effSec->setText(QStringLiteral("7.18"));
        const R84EffResult spi = panel.runEffEval();
        QCOMPARE(spi.status.error, 0);
        QVERIFY(spi.computed);
        QVERIFY(spi.efficiency > 0.99 && spi.efficiency < 1.01);

        // AMD vendor -> no-op
        vendorCombo->setCurrentIndex(1);
        const R84EffResult amdRes = panel.runEffEval();
        QCOMPARE(amdRes.status.error, 0);
        QVERIFY(amdRes.amdUnimplementedNoOp);
        vendorCombo->setCurrentIndex(0);

        // S08-B3 zero-frequency guard
        effFreq->setText(QStringLiteral("0"));
        const R84EffResult zeroSafe = panel.runEffEval();
        QCOMPARE(zeroSafe.status.error, -EINVAL);
        QVERIFY(zeroSafe.zeroFreqGuarded);
        QCOMPARE(panel.lastDialogMessage(), QStringLiteral("Missing Param!"));

        policyCombo->setCurrentIndex(1);
        const R84EffResult zeroReplay = panel.runEffEval();
        QCOMPARE(zeroReplay.status.error, -EDOM);
        QVERIFY(zeroReplay.legacyZeroFreqUnguardedWitnessed);
    }

    void dbQueryIntelVfGatedLiveAndOffline() {
        auto bus = std::make_shared<GuiMockLowLevelBus>();
        auto ec = std::make_shared<GuiMockEc>();
        ec->setByte(4u, 5u, 1u);
        auto sampler = std::make_shared<GuiScriptedSampler>(1180, 120);
        const R9PanelLiveContext ctx = makeMockContext(bus, ec, nullptr, nullptr);

        R9D12DbQueryPanel panel(ctx);
        panel.setSampleSource(sampler);

        // 1. Offline mode (default): succeeds with 16 points & ZERO live bus writes!
        const R84IntelVfPlotResult offRes = panel.runIntelVf(false, true);
        QCOMPARE(offRes.status.error, 0);
        QCOMPARE(static_cast<int>(offRes.curve.size()), 16);
        QCOMPARE(offRes.pass2.restoredDomain5Cmd, static_cast<std::uint32_t>(0x80000511u));
        QVERIFY(offRes.pass2.domain5RestoredIntact);
        QCOMPARE(static_cast<int>(bus->msrWrites_.size()), 0);
        QCOMPARE(ec->writeCalls_, 0u);
        QCOMPARE(panel.curveWidget()->seriesCount(), 2);

        // Compare Non-AVX vs AVX offline
        QCOMPARE(panel.runIntelVfCompare(), 0);
        QCOMPARE(panel.resultsTable()->rowCount(), 16);
        QCOMPARE(panel.resultsTable()->item(0, 3)->text(), QStringLiteral("20"));

        // 2. Live Hardware Mode + Confirmation DECLINED -> ZERO live writes!
        auto *liveCheck = panel.findChild<QCheckBox *>(QStringLiteral("r9D12DbLiveModeCheck"));
        liveCheck->setChecked(true);
        int confirmCalls = 0;
        panel.setConfirmHook([&confirmCalls](const QString &, const QString &) {
            ++confirmCalls;
            return false;
        });
        const R84IntelVfPlotResult declined = panel.runIntelVf(false, true);
        QCOMPARE(declined.status.error, -ECANCELED);
        QCOMPARE(confirmCalls, 1);
        QCOMPARE(static_cast<int>(bus->msrWrites_.size()), 0);
        QCOMPARE(ec->writeCalls_, 0u);

        // 3. Live Hardware Mode + Confirmation ACCEPTED -> executes live & restores Domain 5 intact!
        panel.setConfirmHook([&confirmCalls](const QString &, const QString &) {
            ++confirmCalls;
            return true;
        });
        const R84IntelVfPlotResult liveRes = panel.runIntelVf(true, true);
        QCOMPARE(liveRes.status.error, 0);
        QCOMPARE(confirmCalls, 2);
        QVERIFY(!bus->msrWrites_.empty());
        QCOMPARE(bus->domain5_, static_cast<std::uint32_t>(0x55667788u));
        QCOMPARE(bus->domain0_, static_cast<std::uint32_t>(0x11223344u));
        QCOMPARE(liveRes.pass2.restoredDomain5Cmd, static_cast<std::uint32_t>(0x80000511u));
        QVERIFY(liveRes.pass2.domain5RestoredIntact);
    }

    void dbQueryHedtQueryGatedWriteAndCsvDir() {
        auto bus = std::make_shared<GuiMockLowLevelBus>();
        auto ec = std::make_shared<GuiMockEc>();
        ec->setByte(0u, 0x45u, 0x99u); // Bank 0 poison byte (MUST NOT be read!)
        ec->setByte(1u, 0x45u, 0x10u); // Real ELF _Z11get_ecram45v: Bank 1, offset 0x45 (0x10 = 10980XE!)
        const R9PanelLiveContext ctx = makeMockContext(bus, ec, nullptr, nullptr);

        R9D12DbQueryPanel panel(ctx);

        // 1. getOutputs in Safe mode uses HEDT_EQ/ prefix (S08-B6)
        panel.findChild<QLineEdit *>(QStringLiteral("r9D12HedtMoboEdit"))->setText(QStringLiteral("PRIME X299-DELUXE"));
        const R84HedtOutputsResult outSafe = panel.runHedtOutputs();
        QCOMPARE(outSafe.status.error, 0);
        QCOMPARE(QString::fromStdString(outSafe.coolerCsvRequested), QStringLiteral("HEDT_EQ/cooler_strix.csv"));
        QVERIFY(!outSafe.legacyMissingHedtEqPrefixWitnessed);

        // Replay mode witnesses S08-B6 missing HEDT_EQ/ prefix (-ENOENT)
        auto *policyCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D12DbPolicyCombo"));
        policyCombo->setCurrentIndex(1);
        const R84HedtOutputsResult outReplay = panel.runHedtOutputs();
        QCOMPARE(outReplay.status.error, -ENOENT);
        QVERIFY(outReplay.legacyMissingHedtEqPrefixWitnessed);
        policyCombo->setCurrentIndex(0);

        // 2. checkVfs plots 15 points (4000..5400 MHz)
        const R84HedtVfCurveResult vf = panel.runHedtCheckVfs();
        QCOMPARE(vf.status.error, 0);
        QCOMPARE(static_cast<int>(vf.vfPoints.size()), 15);
        QCOMPARE(panel.curveWidget()->seriesCount(), 1);

        // 3. X2999 Mode 0 Predict generates newline-delimited vid.csv (D12-H3)
        const R84HedtX2999Result m0 = panel.runHedtX2999(R84HedtX2999Mode::Predict);
        QCOMPARE(m0.status.error, 0);
        QVERIFY(m0.vidCsvWritten);
        QVERIFY(!panel.lastGeneratedVidCsv().isEmpty());
        QVERIFY(panel.lastGeneratedVidCsv().contains(QLatin1Char('\n')));
        QVERIFY(!panel.lastGeneratedVidCsv().contains(QLatin1Char(',')));

        // 4. X2999 Mode 1 ReadAndSet: blocked when unarmed checkbox!
        auto *liveCheck = panel.findChild<QCheckBox *>(QStringLiteral("r9D12DbLiveModeCheck"));
        auto *armCheck = panel.findChild<QCheckBox *>(QStringLiteral("r9D12HedtArmWriteCheck"));
        panel.findChild<QSpinBox *>(QStringLiteral("r9D12HedtCoresSpin"))->setValue(18);
        liveCheck->setChecked(true);
        armCheck->setChecked(false);
        const R84HedtX2999Result m1Unarmed = panel.runHedtX2999(R84HedtX2999Mode::ReadAndSet);
        QCOMPARE(m1Unarmed.status.error, -EPERM);
        QVERIFY(m1Unarmed.writeBlockedBySafeGuard);
        QCOMPARE(static_cast<int>(bus->msrWrites_.size()), 0);

        // Armed + confirmation declined -> -ECANCELED, 0 writes!
        armCheck->setChecked(true);
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        const R84HedtX2999Result m1Declined = panel.runHedtX2999(R84HedtX2999Mode::ReadAndSet);
        QCOMPARE(m1Declined.status.error, -ECANCELED);
        QCOMPARE(static_cast<int>(bus->msrWrites_.size()), 0);

        // Armed + confirmation accepted -> D12-C1 writes tiered MSR 0x1AD & shifted AVX2 (<<5) MSR 0x150 (NO 0x1AE!)
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        const R84HedtX2999Result m1Applied = panel.runHedtX2999(R84HedtX2999Mode::ReadAndSet);
        QCOMPARE(m1Applied.status.error, 0);
        QVERIFY(m1Applied.wroteMsr1Ad && !m1Applied.wroteMsr1Ae);
        QCOMPARE(m1Applied.hwWritesPerformed, 2u);
        QCOMPARE(static_cast<unsigned>(bus->msrWrites_.size()), 2u);
        QCOMPARE(bus->msrWrites_[1].reg, static_cast<std::uint32_t>(0x150u));
        QCOMPARE(bus->msrWrites_[1].value >> 32u, static_cast<std::uint64_t>(0x8000001bu));
        QCOMPARE(bus->msrWrites_[1].value & 0xffffffffu,
                 static_cast<std::uint64_t>((m1Applied.predictedAvxOffset & 0x1f) << 5u));

        // 5. X2999 Mode 2 CheckBios reads live EC bank 1 offset 0x45 & checks D12-C3 CPU brand SKU table!
        panel.findChild<QLineEdit *>(QStringLiteral("r9D12HedtMoboEdit"))->setText(
            QStringLiteral("ROG RAMPAGE VI EXTREME ENCORE"));
        const R84HedtX2999Result m2Ok = panel.runHedtX2999(R84HedtX2999Mode::CheckBios);
        QCOMPARE(m2Ok.status.error, 0);
        QVERIFY(m2Ok.biosEcRam45Match);
        QVERIFY(ec->readCalls_ >= 1u);

        // D12-C3: Switching CPU brand to 7980XE expects 0x07 -> mismatches 0x10 until EC matches 0x07
        panel.findChild<QLineEdit *>(QStringLiteral("r9D12HedtBrandEdit"))->setText(
            QStringLiteral("Intel Core i9-7980XE"));
        QVERIFY(!panel.runHedtX2999(R84HedtX2999Mode::CheckBios).biosEcRam45Match);
        ec->setByte(1u, 0x45u, 0x07u);
        QVERIFY(panel.runHedtX2999(R84HedtX2999Mode::CheckBios).biosEcRam45Match);

        // Live EC read error MUST fail closed (NOT fall back to stale UI text!)
        ec->failReadErr_ = -EIO;
        const R84HedtX2999Result m2Err = panel.runHedtX2999(R84HedtX2999Mode::CheckBios);
        QCOMPARE(m2Err.status.error, -EIO);
        QVERIFY(!m2Err.biosEcRam45Match);
        ec->failReadErr_ = 0;

        // 6. Local HEDT_EQ CSV directory loader (D12-C2 q[7]=freq, q[11]=worstVid)
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        {
            QFile f(tmpDir.filePath(QStringLiteral("V.csv")));
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("10000\n-10000\n10000\n-10000\n10000\n-10000\n"
                    "0\n0.25\n0\n0\n0\n0.10\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n0\n");
        }
        QVERIFY(panel.loadHedtCsvDirectory(tmpDir.path()));
        panel.clearHedtDisplays();
        QCOMPARE(panel.resultsTable()->rowCount(), 0);

        // W-03: OCTOOL_SUPPRESS_DIALOGS env var suppresses QFileDialog even with setSuppressDialogs(false)
        qputenv("OCTOOL_SUPPRESS_DIALOGS", "1");
        panel.setSuppressDialogs(false);
        panel.findChild<QPushButton *>(QStringLiteral("r9D12DbLoadDatasetBtn"))->click();
        QVERIFY(panel.statusText().contains(QStringLiteral("suppressed")));
        panel.findChild<QPushButton *>(QStringLiteral("r9D12DbLoadHedtDirBtn"))->click();
        QVERIFY(panel.statusText().contains(QStringLiteral("suppressed")));
        panel.setSuppressDialogs(true);
        qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
    }

    void dbQueryIntelClientGuardGatedLiveAndDatasetExport() {
        auto bus = std::make_shared<GuiMockLowLevelBus>();
        auto sampler = std::make_shared<GuiScriptedSampler>(1210, 80);
        const R9PanelLiveContext ctx = makeMockContext(bus, nullptr, nullptr, nullptr);

        R9D12DbQueryPanel panel(ctx);
        panel.setSampleSource(sampler);

        // 1. Plot before Get triggers canonical "Run Get First!" guard (-EAGAIN)
        const R84IntelClientPlotResult earlyPlot = panel.runIntelClientPlot();
        QCOMPARE(earlyPlot.status.error, -EAGAIN);
        QVERIFY(earlyPlot.runGetFirstTriggered);
        QCOMPARE(panel.lastDialogMessage(), QStringLiteral("Run Get First!"));

        // 2. AMD rejection gate ("Not Supported!")
        auto *amdCheck = panel.findChild<QCheckBox *>(QStringLiteral("r9D12ClientIsAmdCheck"));
        amdCheck->setChecked(true);
        const R84IntelClientGetResult amdGet = panel.runIntelClientGet();
        QCOMPARE(amdGet.status.error, -ENOTSUP);
        QVERIFY(amdGet.amdRejected);
        QCOMPARE(panel.lastDialogMessage(), QStringLiteral("Not Supported!"));
        amdCheck->setChecked(false);

        // 3. Live mode confirmation gate for Intel Client Get
        auto *liveCheck = panel.findChild<QCheckBox *>(QStringLiteral("r9D12DbLiveModeCheck"));
        liveCheck->setChecked(true);
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        QCOMPARE(panel.runIntelClientGet().status.error, -ECANCELED);
        QCOMPARE(static_cast<int>(bus->msrWrites_.size()), 0);

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        const R84IntelClientGetResult liveGet = panel.runIntelClientGet();
        QCOMPARE(liveGet.status.error, 0);
        QCOMPARE(static_cast<int>(liveGet.curveNonAvx.size()), 15);
        QVERIFY(bus->msrWrites_.size() >= 2u); // MSR 0x1AD lock + restore

        // Now Plot succeeds with 3 series (Non-AVX / AVX / Cache)!
        const R84IntelClientPlotResult plotOk = panel.runIntelClientPlot();
        QCOMPARE(plotOk.status.error, 0);
        QCOMPARE(panel.curveWidget()->seriesCount(), 3);
        QCOMPARE(panel.resultsTable()->rowCount(), 15);

        // Swapping sampler via setSampleSource() resets clientController_ cleanly (no stale reference!)
        auto sampler2 = std::make_shared<GuiScriptedSampler>(1230, 85);
        panel.setSampleSource(sampler2);
        const R84IntelClientPlotResult afterSwapPlot = panel.runIntelClientPlot();
        QCOMPARE(afterSwapPlot.status.error, -EAGAIN);
        QVERIFY(afterSwapPlot.runGetFirstTriggered);

        // CLI string-named eff-eval JSON datasets (benchmark & vendor string aliases + invalid rejection)
        QVERIFY(panel.loadDatasetJsonText(
            QStringLiteral("{\"benchmark\":\"pifast\",\"vendor\":\"intel\",\"cores\":1,\"freq_mhz\":5000,\"seconds\":12.74}")));
        QCOMPARE(panel.findChild<QComboBox *>(QStringLiteral("r9D12EffBenchCombo"))->currentIndex(),
                 static_cast<int>(R84EffBenchmark::PiFast));
        QCOMPARE(panel.findChild<QComboBox *>(QStringLiteral("r9D12EffVendorCombo"))->currentIndex(), 0);
        QVERIFY(panel.loadDatasetJsonText(
            QStringLiteral("{\"benchmark\":\"superpi-1m\",\"vendor\":\"amd\",\"cores\":1,\"freq_mhz\":5000,\"seconds\":7.18}")));
        QCOMPARE(panel.findChild<QComboBox *>(QStringLiteral("r9D12EffBenchCombo"))->currentIndex(),
                 static_cast<int>(R84EffBenchmark::SuperPi1M));
        QCOMPARE(panel.findChild<QComboBox *>(QStringLiteral("r9D12EffVendorCombo"))->currentIndex(), 1);
        QVERIFY(!panel.loadDatasetJsonText(
            QStringLiteral("{\"benchmark\":\"nonexistent-bench\",\"vendor\":\"intel\"}")));

        // 4. Local CSV/JSON dataset load NEVER triggers live writes, plus CSV/JSON exports!
        const std::size_t writesBeforeLoad = bus->msrWrites_.size();
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString jsonPath = tmpDir.filePath(QStringLiteral("dataset.json"));
        {
            QFile f(jsonPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("{\"tool\":\"intel-client\",\"is_amd\":false,\"sample_count\":10,\"vid_samples\":[1180,1200,1220]}");
        }
        QVERIFY(panel.loadDatasetFile(jsonPath));
        QCOMPARE(bus->msrWrites_.size(), writesBeforeLoad); // ZERO live writes during file load!

        const QString csvPath = tmpDir.filePath(QStringLiteral("samples.csv"));
        {
            QFile f(csvPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("freq_mhz,vid_mv,die_sense_mv\n4000,1120,1040\n4500,1200,1110\n5000,1290,1180\n");
        }
        QVERIFY(panel.loadDatasetFile(csvPath));
        QCOMPARE(panel.resultsTable()->rowCount(), 3);
        QCOMPARE(panel.curveWidget()->seriesCount(), 2);

        const QString outCsv = tmpDir.filePath(QStringLiteral("out.csv"));
        const QString outJson = tmpDir.filePath(QStringLiteral("out.json"));
        QVERIFY(panel.exportResultsCsv(outCsv));
        QVERIFY(panel.exportResultsJson(outJson));
        QVERIFY(QFile::exists(outCsv));
        QVERIFY(QFile::exists(outJson));
    }

    void btRemoteCodecStatusAndRoundTrip() {
        R9PanelLiveContext ctx;
        ctx.suppressDialogs = true;
        R9D12BtRemotePanel panel(ctx);

        // 1. status subcommand (unbound transport honestly reported, zero external BT library)
        QCOMPARE(panel.refreshStatus(), 0);
        QVERIFY(!panel.hasBoundBluetoothTransport());
        QVERIFY(panel.resultsTable()->rowCount() >= 5);

        auto *opCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D12BtEncOpcodeCombo"));
        auto *freqSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D12BtEncFreqSpin"));
        auto *vrmSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D12BtEncVrmRailsSpin"));
        auto *msrEdit = panel.findChild<QLineEdit *>(QStringLiteral("r9D12BtEncMsr19cEdit"));
        auto *policyCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D12BtPolicyCombo"));
        auto *copyBtn = panel.findChild<QPushButton *>(QStringLiteral("r9D12BtEncCopyToDecBtn"));
        auto *decEdit = panel.findChild<QPlainTextEdit *>(QStringLiteral("r9D12BtDecHexEdit"));

        // 2. Opcode 0 (7,724 B) + rail cap (>19 -> 19) + round-trip decode
        opCombo->setCurrentIndex(0);
        vrmSpin->setValue(25);
        QCOMPARE(panel.encodeCurrentPacket(), 0);
        QCOMPARE(panel.lastEncodedFrame().size(), kR84BtOpcode0FrameBytes);
        copyBtn->click();
        QCOMPARE(panel.decodeHexFrame(decEdit->toPlainText(), -1), 0);

        // 3. Opcode 1 with freq == 0 (S09-B5 div-by-zero guard!)
        opCombo->setCurrentIndex(1);
        freqSpin->setValue(0);
        QCOMPARE(panel.encodeCurrentPacket(), 0);
        QCOMPARE(panel.lastEncodedFrame().size(), static_cast<std::size_t>(2 + 8));
        QCOMPARE(panel.lastEncodedFrame()[2], static_cast<std::uint8_t>(0u));
        copyBtn->click();
        QCOMPARE(panel.decodeHexFrame(decEdit->toPlainText(), 1), 0);
        freqSpin->setValue(5000);

        // 4. Opcode 2 Intel DTS S09-B6 (0x7F Safe -> 95C vs 0xFE Replay -> 224C!)
        opCombo->setCurrentIndex(2);
        msrEdit->setText(QStringLiteral("0x00850000"));
        policyCombo->setCurrentIndex(0);
        QCOMPARE(panel.encodeCurrentPacket(), 0);
        QCOMPARE(panel.lastEncodedFrame().size(), static_cast<std::size_t>(2 + 7 * 8));
        QCOMPARE(panel.lastEncodedFrame()[4], static_cast<std::uint8_t>(95u)); // 100 - (0x85 & 0x7F) = 95
        copyBtn->click();
        QCOMPARE(panel.decodeHexFrame(decEdit->toPlainText(), 2), 0);

        policyCombo->setCurrentIndex(1);
        QCOMPARE(panel.encodeCurrentPacket(), 0);
        QCOMPARE(panel.lastEncodedFrame()[4], static_cast<std::uint8_t>(224u)); // Replay 0xFE witness
        policyCombo->setCurrentIndex(0);

        // 5. Opcode 3 VRM telemetry + cap <= 19 + round-trip decode
        opCombo->setCurrentIndex(3);
        vrmSpin->setValue(24);
        QCOMPARE(panel.encodeCurrentPacket(), 0);
        QCOMPARE(panel.lastEncodedFrame().size(), static_cast<std::size_t>(2 + 8 * 19));
        copyBtn->click();
        QCOMPARE(panel.decodeHexFrame(decEdit->toPlainText(), 3), 0);

        // 6. Malformed hex & oversized payload rejections
        QCOMPARE(panel.decodeHexFrame(QStringLiteral("ZZZZ"), -1), -EINVAL);
        QCOMPARE(panel.decodeHexFrame(QStringLiteral("01 00 f"), -1), -EINVAL);
        const QString hugeHex = QString(static_cast<int>((kR84BtMaxSafeFrameBytes + 4u) * 2u), QLatin1Char('a'));
        QCOMPARE(panel.decodeHexFrame(hugeHex, -1), -EMSGSIZE);
    }

    void btRemoteSessionFsmAndSafetyBugs() {
        auto bt = std::make_shared<GuiMockBtTransport>();
        R8BtAdapterInfo a0;
        a0.address = "AA:BB:CC:DD:EE:01";
        a0.name = "hci0";
        R8BtAdapterInfo a1;
        a1.address = "AA:BB:CC:DD:EE:02";
        a1.name = "hci1";
        bt->adapters_.push_back(a0);
        bt->adapters_.push_back(a1);
        auto clk = std::make_shared<GuiTestClock>();

        const R9PanelLiveContext ctx = makeMockContext(nullptr, nullptr, bt, clk);
        R9D12BtRemotePanel panel(ctx);
        QSignalSpy closeSpy(&panel, SIGNAL(panelSessionClosed(bool)));

        // 1. Initialize + adapter switch
        QCOMPARE(panel.initializeSession(), 0);
        QCOMPARE(bt->lastServerAddr_, std::string("AA:BB:CC:DD:EE:01"));
        QCOMPARE(bt->lastSdp_.serviceUuid, std::string(kR84BtServiceUuid));
        QCOMPARE(panel.switchSelectedAdapter(1), 0);
        QCOMPARE(bt->lastServerAddr_, std::string("AA:BB:CC:DD:EE:02"));

        // 2. 500 ms Tick -> Discovering -> ServiceDiscovered -> Tick -> Connected
        QCOMPARE(panel.stepSessionTick(), 0);
        QCOMPARE(static_cast<int>(panel.sessionState()), static_cast<int>(R8BtSessionState::Discovering));
        QCOMPARE(bt->lastDiscoveryUuid_, std::string(kR84BtServiceUuid));

        R8BtServiceRecord svc;
        svc.deviceAddress = "12:34:56:78:9A:BC";
        svc.deviceName = "RemotePhone";
        svc.serviceName = kR84BtSdpServiceName;
        svc.serviceUuid = kR84BtServiceUuid;
        svc.rfcommPort = 3u;
        QVERIFY(panel.injectDiscoveredService(svc));
        QVERIFY(!panel.injectDiscoveredService(svc)); // Deduplicated!
        QCOMPARE(static_cast<int>(panel.sessionState()), static_cast<int>(R8BtSessionState::ServiceReady));

        QCOMPARE(panel.stepSessionTick(), 0);
        QCOMPARE(static_cast<int>(panel.sessionState()), static_cast<int>(R8BtSessionState::Connected));
        QCOMPARE(bt->connectCalls_, 1u);

        // 3. Dispatch Opcodes 0..3 over connected session
        panel.findChild<QSpinBox *>(QStringLiteral("r9D12BtEncPhysicalCoresSpin"))->setValue(4);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D12BtEncVrmRailsSpin"))->setValue(2);
        const std::size_t expectedLen[4] = {7724u, 6u, 30u, 18u};
        for (std::uint16_t op = 0u; op < 4u; ++op) {
            std::vector<std::uint8_t> reply;
            QCOMPARE(panel.dispatchClientRequestOpcode(op, &reply), 0);
            QCOMPARE(reply.size(), expectedLen[op]);
            QCOMPARE(bt->writes_.back().bytes.size(), expectedLen[op]);
        }

        // 4. S09-B2 oversized 50,001-byte incoming frame rejected cleanly with -EMSGSIZE
        const std::vector<std::uint8_t> hugeRx(kR84BtLegacyReadChunkBytes + 1u, 0x5au);
        QCOMPARE(panel.injectRawIncomingFrame(hugeRx), -EMSGSIZE);

        // 5. S09-B9 socket error cleans up client (0 leaks) & enters Reconnecting
        QCOMPARE(panel.simulateSocketError(QStringLiteral("Link drop")), 0);
        QCOMPARE(static_cast<int>(panel.sessionState()), static_cast<int>(R8BtSessionState::Reconnecting));

        // Reconnect cleanly, then clean disconnect
        QCOMPARE(panel.stepSessionTick(), 0);
        QVERIFY(panel.injectDiscoveredService(svc));
        QCOMPARE(panel.stepSessionTick(), 0);
        QCOMPARE(static_cast<int>(panel.sessionState()), static_cast<int>(R8BtSessionState::Connected));
        QCOMPARE(panel.disconnectActiveClient(), 0);
        QCOMPARE(static_cast<int>(panel.sessionState()), static_cast<int>(R8BtSessionState::Reconnecting));

        // 6. Auto-poll toggle starts & stops QTimer cleanly without hang
        auto *autoPoll = panel.findChild<QCheckBox *>(QStringLiteral("r9D12BtAutoPollCheck"));
        autoPoll->setChecked(true);
        QVERIFY(panel.isAutoPollRunning());
        autoPoll->setChecked(false);
        QVERIFY(!panel.isAutoPollRunning());

        // 7. S09-B1: closeSession() NEVER requests application quit in Safe mode!
        const R8BtCloseResult cr = panel.closeSession();
        QVERIFY(cr.panelClosed && cr.amClosedEmitted);
        QVERIFY(!cr.requestsApplicationQuit);
        QCOMPARE(static_cast<int>(panel.sessionState()), static_cast<int>(R8BtSessionState::Closed));
        QCOMPARE(closeSpy.count(), 1);
        QCOMPARE(closeSpy.at(0).at(0).toBool(), false);

        // 8. Unbound loopback fallback + offline JSON + export
        R9PanelLiveContext offCtx;
        offCtx.suppressDialogs = true;
        R9D12BtRemotePanel offPanel(offCtx);
        QCOMPARE(offPanel.initializeSession(), 0);
        QVERIFY(offPanel.loadOfflineJsonText(QStringLiteral("{\"opcode\":3,\"vrm_rails\":4}")));
        QCOMPARE(offPanel.lastEncodedFrame().size(), static_cast<std::size_t>(2 + 8 * 4));

        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        QVERIFY(offPanel.exportResultsCsv(tmpDir.filePath(QStringLiteral("bt.csv"))));
        QVERIFY(offPanel.exportResultsJson(tmpDir.filePath(QStringLiteral("bt.json"))));

        // W-03: OCTOOL_SUPPRESS_DIALOGS suppresses BT Load JSON dialog
        qputenv("OCTOOL_SUPPRESS_DIALOGS", "1");
        offPanel.setSuppressDialogs(false);
        offPanel.findChild<QPushButton *>(QStringLiteral("r9D12BtLoadJsonBtn"))->click();
        QVERIFY(offPanel.statusText().contains(QStringLiteral("suppressed")));
        offPanel.setSuppressDialogs(true);
        qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
        offPanel.close();
    }

    void dbQueryAmdHostRefusesIntelOnlyLivePaths() {
        auto bus = std::make_shared<GuiMockLowLevelBus>();
        bus->cpuVendorMode_ = 1; // AuthenticAMD
        auto ec = std::make_shared<GuiMockEc>();
        ec->setByte(1u, 0x45u, 0x10u);
        ec->setByte(4u, 5u, 1u);
        auto sampler = std::make_shared<GuiScriptedSampler>(1210, 80);

        const R9PanelLiveContext ctx = makeMockContext(bus, ec, nullptr, nullptr);
        R9D12DbQueryPanel panel(ctx);
        panel.setSampleSource(sampler);

        // STRICT INVARIANT: ZERO ctor I/O (including ZERO cpuid calls)!
        QCOMPARE(bus->cpuidCalls_, 0u);
        QCOMPARE(bus->readCalls_, 0u);
        QCOMPARE(static_cast<int>(bus->msrWrites_.size()), 0);
        QCOMPARE(ec->readCalls_, 0u);
        QCOMPARE(ec->writeCalls_, 0u);

        // Offline paths remain 100% functional on an AMD host with ZERO live HW ops!
        QCOMPARE(panel.runDieSensePredict().status.error, 0);
        QCOMPARE(panel.runEffEval().status.error, 0);
        QCOMPARE(panel.runIntelVf(false, true).status.error, 0);
        QCOMPARE(panel.runIntelVfCompare(), 0);
        QCOMPARE(panel.runHedtOutputs().status.error, 0);
        QCOMPARE(panel.runHedtX2999(R84HedtX2999Mode::Predict).status.error, 0);
        QCOMPARE(panel.runIntelClientGet().status.error, 0);
        QCOMPARE(bus->cpuidCalls_, 0u);
        QCOMPARE(bus->readCalls_, 0u);
        QCOMPARE(static_cast<int>(bus->msrWrites_.size()), 0);
        QCOMPARE(ec->readCalls_, 0u);
        QCOMPARE(ec->writeCalls_, 0u);

        // Live mode: cancelled confirmation dialogs remain 0-I/O (0 cpuid, 0 MSR, 0 EC)!
        auto *liveCheck = panel.findChild<QCheckBox *>(QStringLiteral("r9D12DbLiveModeCheck"));
        auto *armCheck = panel.findChild<QCheckBox *>(QStringLiteral("r9D12HedtArmWriteCheck"));
        QVERIFY(liveCheck && armCheck);
        liveCheck->setChecked(true);
        armCheck->setChecked(true);
        panel.setConfirmHook([](const QString &, const QString &) { return false; });

        QCOMPARE(panel.runIntelVf(false, true).status.error, -ECANCELED);
        QCOMPARE(panel.runIntelVfCompare(), -ECANCELED);
        QCOMPARE(panel.runHedtX2999(R84HedtX2999Mode::ReadAndSet).status.error, -ECANCELED);
        QCOMPARE(panel.runIntelClientGet().status.error, -ECANCELED);
        QCOMPARE(bus->cpuidCalls_, 0u);
        QCOMPARE(bus->readCalls_, 0u);
        QCOMPARE(static_cast<int>(bus->msrWrites_.size()), 0);
        QCOMPARE(ec->readCalls_, 0u);
        QCOMPARE(ec->writeCalls_, 0u);

        // Live mode confirmed on AuthenticAMD -> -ENODEV with 0 MSR & 0 EC ops!
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        const R84IntelVfPlotResult vfRes = panel.runIntelVf(false, true);
        QCOMPARE(vfRes.status.error, -ENODEV);
        QVERIFY(panel.statusText().contains(QStringLiteral("AuthenticAMD")));

        QCOMPARE(panel.runIntelVfCompare(), -ENODEV);
        QVERIFY(panel.statusText().contains(QStringLiteral("AuthenticAMD")));

        const R84HedtX2999Result hedtWrite = panel.runHedtX2999(R84HedtX2999Mode::ReadAndSet);
        QCOMPARE(hedtWrite.status.error, -ENODEV);
        QCOMPARE(hedtWrite.hwWritesPerformed, 0u);
        QVERIFY(!hedtWrite.wroteMsr1Ad && !hedtWrite.wroteMsr1Ae);

        const R84HedtX2999Result hedtBios = panel.runHedtX2999(R84HedtX2999Mode::CheckBios);
        QCOMPARE(hedtBios.status.error, -ENODEV);

        const R84IntelClientGetResult clientRes = panel.runIntelClientGet();
        QCOMPARE(clientRes.status.error, -ENODEV);
        QVERIFY(clientRes.amdRejected);

        QCOMPARE(bus->readCalls_, 0u);
        QCOMPARE(static_cast<int>(bus->msrWrites_.size()), 0);
        QCOMPARE(ec->readCalls_, 0u);
        QCOMPARE(ec->writeCalls_, 0u);
        QVERIFY(bus->cpuidCalls_ >= 5u);

        // Positive check: switching bus to GenuineIntel allows all live D12 paths to pass!
        bus->cpuVendorMode_ = 2; // GenuineIntel
        QCOMPARE(panel.runIntelVf(false, true).status.error, 0);
        QCOMPARE(panel.runIntelVfCompare(), 0);
        QCOMPARE(panel.runHedtX2999(R84HedtX2999Mode::ReadAndSet).status.error, 0);
        QCOMPARE(panel.runHedtX2999(R84HedtX2999Mode::CheckBios).status.error, 0);
        QCOMPARE(panel.runIntelClientGet().status.error, 0);
    }
};

QTEST_MAIN(R9D12GuiTest)
#include "r9_d12_gui_test.moc"
