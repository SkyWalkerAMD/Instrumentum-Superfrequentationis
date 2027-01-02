// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d11_ui_util_widget.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFont>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

class TestClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        return 0;
    }
    std::uint64_t now_ = 0;
};

class TestLowLevelBus final : public R8LowLevelBus {
public:
    struct PciWriteRec {
        unsigned bus;
        unsigned dev;
        unsigned fn;
        std::uint16_t off;
        int width;
        std::uint32_t value;
    };
    struct MsrWriteRec {
        unsigned cpu;
        std::uint32_t reg;
        std::uint64_t value;
    };

    void setMsr(unsigned cpu, std::uint32_t reg, std::uint64_t val) {
        msrs_[std::make_pair(cpu, reg)] = val;
    }
    void setPci(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off, std::uint32_t val) {
        pcis_[pciKey(bus, dev, fn, off)] = val;
    }
    void setSmn(std::uint32_t addr, std::uint32_t val) {
        smn_[addr] = val;
    }
    void setCpuId(unsigned cpu, std::uint32_t leaf,
                  std::uint32_t eax, std::uint32_t ebx, std::uint32_t ecx, std::uint32_t edx) {
        CpuIdReply r;
        r.error = 0;
        r.words[0] = eax;
        r.words[1] = ebx;
        r.words[2] = ecx;
        r.words[3] = edx;
        cpuids_[std::make_pair(cpu, leaf)] = r;
    }
    void setVendorString(const char vendor12[12], unsigned cpu = 0u) {
        const std::uint32_t ebx =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[0])) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[1])) << 8u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[2])) << 16u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[3])) << 24u);
        const std::uint32_t edx =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[4])) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[5])) << 8u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[6])) << 16u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[7])) << 24u);
        const std::uint32_t ecx =
            static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[8])) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[9])) << 8u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[10])) << 16u) |
            (static_cast<std::uint32_t>(static_cast<std::uint8_t>(vendor12[11])) << 24u);
        setCpuId(cpu, 0u, 0x10u, ebx, ecx, edx);
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override {
        ++ioCount;
        out = 0;
        return -ENOTSUP;
    }
    int ioWrite(std::uint16_t, int, std::uint32_t) override {
        ++ioCount;
        return -ENOTSUP;
    }
    int ecRead(std::uint8_t, std::uint8_t &out) override {
        ++ioCount;
        out = 0;
        return -ENOTSUP;
    }
    int ecWrite(std::uint8_t, std::uint8_t) override {
        ++ioCount;
        return -ENOTSUP;
    }
    int memRead(std::uint64_t, int, std::uint64_t &out) override {
        ++ioCount;
        out = 0;
        return -ENOTSUP;
    }
    int memWrite(std::uint64_t, int, std::uint64_t) override {
        ++ioCount;
        return -ENOTSUP;
    }
    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int, std::uint32_t &out) override {
        ++ioCount;
        if (bus == 0u && dev == 0u && fn == 0u && off == 0xE4u && hasLastSmnE0_) {
            const std::map<std::uint32_t, std::uint32_t>::const_iterator sit = smn_.find(lastSmnE0_);
            if (sit != smn_.end()) {
                out = sit->second;
                return 0;
            }
        }
        const std::map<std::uint64_t, std::uint32_t>::const_iterator it =
            pcis_.find(pciKey(bus, dev, fn, off));
        if (it == pcis_.end()) {
            out = 0;
            return -ENOENT;
        }
        out = it->second;
        return 0;
    }
    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        ++ioCount;
        PciWriteRec rec;
        rec.bus = bus;
        rec.dev = dev;
        rec.fn = fn;
        rec.off = off;
        rec.width = width;
        rec.value = value;
        pciWrites.push_back(rec);
        pcis_[pciKey(bus, dev, fn, off)] = value;
        if (bus == 0u && dev == 0u && fn == 0u && off == 0xE0u) {
            lastSmnE0_ = value;
            hasLastSmnE0_ = true;
        }
        return 0;
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        ++ioCount;
        ++msrReadCount;
        msrReads.push_back(std::make_pair(cpu, reg));
        const std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t>::const_iterator it =
            msrs_.find(std::make_pair(cpu, reg));
        if (it == msrs_.end()) {
            out = 0;
            return -ENOENT;
        }
        out = it->second;
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        ++ioCount;
        MsrWriteRec rec;
        rec.cpu = cpu;
        rec.reg = reg;
        rec.value = value;
        msrWrites.push_back(rec);
        if (reg == 0x150u && ((value >> 32u) == 0x80000010u)) {
            msrs_[std::make_pair(cpu, reg)] = sprMailboxReadback;
        }
        return 0;
    }
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t) override {
        ++ioCount;
        std::map<std::pair<unsigned, std::uint32_t>, CpuIdReply>::const_iterator it =
            cpuids_.find(std::make_pair(cpu, leaf));
        if (it == cpuids_.end() && cpu != 0u) {
            it = cpuids_.find(std::make_pair(0u, leaf));
        }
        if (it != cpuids_.end()) return it->second;
        CpuIdReply r;
        r.error = -ENOTSUP;
        return r;
    }
    R8Clock &clock() override { return clock_; }

    TestClock clock_;
    std::atomic<int> ioCount{0};
    std::atomic<int> msrReadCount{0};
    std::uint64_t sprMailboxReadback = UINT64_C(0x0000000055A00032);
    std::vector<std::pair<unsigned, std::uint32_t>> msrReads;
    std::vector<MsrWriteRec> msrWrites;
    std::vector<PciWriteRec> pciWrites;

private:
    static std::uint64_t pciKey(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) {
        return (static_cast<std::uint64_t>(bus) << 32u) |
               (static_cast<std::uint64_t>(dev) << 24u) |
               (static_cast<std::uint64_t>(fn) << 16u) |
               static_cast<std::uint64_t>(off);
    }

    bool hasLastSmnE0_ = false;
    std::uint32_t lastSmnE0_ = 0u;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs_;
    std::map<std::uint64_t, std::uint32_t> pcis_;
    std::map<std::uint32_t, std::uint32_t> smn_;
    std::map<std::pair<unsigned, std::uint32_t>, CpuIdReply> cpuids_;
};

class TestEcTransport final : public R8EcTransport {
public:
    void setByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t val) {
        data_[std::make_pair(bank, offset)] = val;
    }
    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        ++readCount;
        const std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t>::const_iterator it =
            data_.find(std::make_pair(bank, offset));
        if (it == data_.end()) {
            out = 0u;
            return -ENOENT;
        }
        out = it->second;
        return 0;
    }
    int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return -EPERM; }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override {
        out = 0u;
        return -ENOTSUP;
    }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return -EPERM; }
    int stopEc() override { return 0; }
    int startEc() override { return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override {
        return -ENOTSUP;
    }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override {
        return -EPERM;
    }

    std::atomic<int> readCount{0};
    std::map<std::pair<std::uint8_t, std::uint8_t>, std::uint8_t> data_;
};

class TestAffinityBackend final : public R84ProcessAffinityBackend {
public:
    int listProcesses(std::vector<R84ProcessEntry> &out) override {
        ++listCalls;
        out = processes;
        return 0;
    }
    int setProcessAffinity(std::uint32_t pid, const R84CpuMask &mask) override {
        ++setCalls;
        applied[pid] = mask;
        return 0;
    }

    std::atomic<int> listCalls{0};
    std::atomic<int> setCalls{0};
    std::vector<R84ProcessEntry> processes;
    std::map<std::uint32_t, R84CpuMask> applied;
};

class TestOcSink final : public R84AffinityOcSink {
public:
    int writeAdlRplRatio(int ratio, const std::vector<unsigned> &) override {
        events.push_back("adl_ratio:" + std::to_string(ratio));
        return 0;
    }
    int writeSprRatio(int ratio, const std::vector<unsigned> &) override {
        events.push_back("spr_ratio:" + std::to_string(ratio));
        return 0;
    }
    int writeAmdRatio(int ratioMHz, int ocvidMv) override {
        events.push_back("amd_ratio:" + std::to_string(ratioMHz) + ":vid:" + std::to_string(ocvidMv));
        return 0;
    }
    int writeClockGenBclkFd0(double bclkMhz) override {
        events.push_back("cg_fd0");
        lastBclk = bclkMhz;
        return 0;
    }
    int writeClockGenBclkFd1(double bclkMhz) override {
        events.push_back("cg_fd1");
        lastBclk = bclkMhz;
        return 0;
    }
    int writeAmdScratch(int scratchIndex, double bclkMhz) override {
        events.push_back("scratch:" + std::to_string(scratchIndex));
        lastScratchBclk = bclkMhz;
        return 0;
    }

    std::vector<std::string> events;
    double lastBclk = 0.0;
    double lastScratchBclk = 0.0;
};

class TestVrmController final : public R8VrmController {
public:
    R8VrmFamily family() const override { return R8VrmFamily::Vrm2825; }
    std::uint8_t address() const override { return 0x40u; }
    int setLoopOrPage(std::uint8_t) override { return 0; }
    R8VrmTransferResult readWord(std::uint16_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override {
        R8VrmTransferResult r;
        r.writeAttempted = true;
        r.rawValue = value;
        writes.push_back(std::make_pair(reg, value));
        return r;
    }
    R8VrmTransferResult readDword(std::uint16_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeDword(std::uint16_t, std::uint32_t) override {
        return R8VrmTransferResult();
    }
    R8VrmTransferResult disableOcp(unsigned) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeSvidCmd(std::uint8_t, std::uint8_t, std::uint32_t) override {
        return R8VrmTransferResult();
    }

    std::vector<std::pair<std::uint16_t, std::uint16_t>> writes;
};

class TestAmdMmioClock final : public R84AmdMmioClock {
public:
    int setBclk(double bclkMhz) override {
        lastBclk = bclkMhz;
        ++setCalls;
        return 0;
    }
    int getBclk(double &outMhz) override {
        outMhz = lastBclk;
        return 0;
    }
    double lastBclk = 100.0;
    int setCalls = 0;
};

R9PanelLiveContext makeTestContext(std::shared_ptr<TestLowLevelBus> bus,
                                   std::shared_ptr<TestEcTransport> ec,
                                   std::shared_ptr<TestAffinityBackend> aff) {
    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.lowLevel = std::move(bus);
    ctx.transports.ec = std::move(ec);
    ctx.transports.affinityBackend = std::move(aff);
    return ctx;
}

} // namespace

class R9D11GuiTest : public QObject {
    Q_OBJECT
private slots:
    void parityCatalogAndZeroCtorIo() {
        const R9ParityEntry *entry = findR9ParityByGuiObject("r9D11UiUtilPanel");
        QVERIFY(entry != nullptr);
        QCOMPARE(QString::fromStdString(entry->featureId), QStringLiteral("r9.d11.ui_util"));
        QCOMPARE(QString::fromStdString(entry->domain), QStringLiteral("D11"));
        QCOMPARE(QString::fromStdString(entry->cliCommand), QStringLiteral("r9-ui-util"));
        QVERIFY(entry->safety == R9WriteSafety::ExplicitApplyConfirm);
        QCOMPARE(static_cast<int>(entry->cliSubcommands.size()), 8);

        auto bus = std::make_shared<TestLowLevelBus>();
        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();

        R9D11UiUtilPanel panel(makeTestContext(bus, ec, aff));
        QCOMPARE(panel.objectName(), QStringLiteral("r9D11UiUtilPanel"));

        // Strictly ZERO hardware I/O or active polling timers in constructor
        QCOMPARE(bus->ioCount.load(), 0);
        QCOMPARE(ec->readCount.load(), 0);
        QCOMPARE(aff->listCalls.load(), 0);
        QCOMPARE(aff->setCalls.load(), 0);
        QVERIFY(!panel.pfTimer()->isActive());
        QVERIFY(!panel.vclampTimer()->isActive());
        QVERIFY(!panel.intelTimer()->isActive());

        // Pure QPainter render sanity check (offscreen & Xvfb)
        panel.resize(960, 720);
        panel.show();
        const QPixmap shot = panel.grab();
        QVERIFY(!shot.isNull() && shot.width() >= 600 && shot.height() >= 400);
    }

    void fontSizeLivePreviewAndFamilyPreservation() {
        const QFont savedAppFont = QApplication::font();
        auto bus = std::make_shared<TestLowLevelBus>();
        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();
        R9D11UiUtilPanel panel(makeTestContext(bus, ec, aff));

        auto *spin = panel.findChild<QSpinBox *>(QStringLiteral("d11FontSpinBox"));
        auto *clampChk = panel.findChild<QCheckBox *>(QStringLiteral("d11FontClampCheck"));
        auto *applyBtn = panel.findChild<QPushButton *>(QStringLiteral("d11FontApplyBtn"));
        auto *resetBtn = panel.findChild<QPushButton *>(QStringLiteral("d11FontResetBtn"));
        auto *boldLbl = panel.findChild<QLabel *>(QStringLiteral("d11FontPreviewBold"));
        auto *monoLbl = panel.findChild<QLabel *>(QStringLiteral("d11FontPreviewMono"));
        QVERIFY(spin && clampChk && applyBtn && resetBtn && boldLbl && monoLbl);

        const QString origMonoFamily = monoLbl->font().family();

        // 1. Valid 14 pt update preserves bold weight & monospace family
        spin->setValue(14);
        applyBtn->click();
        QVERIFY(panel.lastFontResult().applied);
        QCOMPARE(panel.lastFontResult().appliedPointSize, 14);
        QCOMPARE(QApplication::font().pointSize(), 14);
        QCOMPARE(boldLbl->font().pointSize(), 14);
        QVERIFY(boldLbl->font().bold());
        QCOMPARE(monoLbl->font().pointSize(), 14);
        QCOMPARE(monoLbl->font().family(), origMonoFamily);
        QVERIFY(monoLbl->font().fixedPitch());

        // 2. Out-of-safe-bounds (96 pt) without clamp -> rejected with -ERANGE
        clampChk->setChecked(false);
        spin->setValue(96);
        applyBtn->click();
        QVERIFY(!panel.lastFontResult().applied);
        QCOMPARE(panel.lastFontResult().error, -ERANGE);
        QCOMPARE(QApplication::font().pointSize(), 14);

        // 3. Out-of-safe-bounds with clamp enabled -> clamped to 48 pt
        clampChk->setChecked(true);
        spin->setValue(96);
        applyBtn->click();
        QVERIFY(panel.lastFontResult().applied);
        QVERIFY(panel.lastFontResult().clamped);
        QCOMPARE(panel.lastFontResult().appliedPointSize, 48);
        QCOMPARE(QApplication::font().pointSize(), 48);

        // 4. Reset to default 10 pt
        resetBtn->click();
        QCOMPARE(panel.lastFontResult().appliedPointSize, 10);
        QCOMPARE(QApplication::font().pointSize(), 10);

        QApplication::setFont(savedAppFont);
    }

    void plotExportCsvJsonAndRoundTrip() {
        auto bus = std::make_shared<TestLowLevelBus>();
        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();
        R9D11UiUtilPanel panel(makeTestContext(bus, ec, aff));
        panel.tabs()->setCurrentIndex(1);

        QVERIFY(panel.exportCurveWidget()->seriesCount() >= 2);
        const QPixmap curveShot = panel.exportCurveWidget()->grab();
        QVERIFY(!curveShot.isNull());
        QVERIFY(panel.exportCurveWidget()->paintCount() >= 1u);

        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString csvPath = tmp.filePath(QStringLiteral("vf_export.csv"));
        const QString jsonPath = tmp.filePath(QStringLiteral("vf_export.json"));

        QVERIFY(panel.exportPlotCsv(csvPath));
        QVERIFY(panel.exportPlotJson(jsonPath));

        QFile csvFile(csvPath);
        QVERIFY(csvFile.open(QIODevice::ReadOnly));
        const QString csvText = QString::fromUtf8(csvFile.readAll());
        QVERIFY(csvText.startsWith(QStringLiteral("Series,X,Y\n")));
        QVERIFY(csvText.contains(QStringLiteral("Curve by Setting")));

        QFile jsonFile(jsonPath);
        QVERIFY(jsonFile.open(QIODevice::ReadOnly));
        const QJsonDocument doc = QJsonDocument::fromJson(jsonFile.readAll());
        QVERIFY(doc.isObject());
        const QJsonObject obj = doc.object();
        QVERIFY(obj.value(QStringLiteral("bounds")).toObject().value(QStringLiteral("valid")).toBool());
        QCOMPARE(obj.value(QStringLiteral("series")).toArray().size(), 2);

        // Load Cores Scaling (7 series x 69 points, D11-H4), then round-trip import the saved 2-series JSON
        panel.loadPlotPreset(4);
        QCOMPARE(panel.exportCurveWidget()->seriesCount(), 7);
        QVERIFY(panel.statusText().contains(QStringLiteral("Number of Cores Scaling")));
        QVERIFY(panel.importPlotJsonFile(jsonPath));
        QCOMPARE(panel.exportCurveWidget()->seriesCount(), 2);

        // W-03: OCTOOL_SUPPRESS_DIALOGS env var suppresses QFileDialog even if setSuppressDialogs(false)
        qputenv("OCTOOL_SUPPRESS_DIALOGS", "1");
        panel.setSuppressDialogs(false);
        auto *impBtn = panel.findChild<QPushButton *>(QStringLiteral("d11PlotImportJsonBtn"));
        auto *capBtn = panel.findChild<QPushButton *>(QStringLiteral("d11LoadCaptureBtn"));
        QVERIFY(impBtn && capBtn);
        impBtn->click();
        QVERIFY(panel.statusText().contains(QStringLiteral("suppressed")));
        capBtn->click();
        QVERIFY(panel.statusText().contains(QStringLiteral("suppressed")));
        panel.setSuppressDialogs(true);
        qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
    }

    void affinityListAndWriteGatedApply() {
        auto bus = std::make_shared<TestLowLevelBus>();
        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();
        aff->processes.push_back(R84ProcessEntry(100u, "bench.exe"));
        aff->processes.push_back(R84ProcessEntry(200u, "worker"));
        aff->processes.push_back(R84ProcessEntry(300u, "daemon"));

        R9D11UiUtilPanel panel(makeTestContext(bus, ec, aff));
        panel.tabs()->setCurrentIndex(2);

        auto *refreshBtn = panel.findChild<QPushButton *>(QStringLiteral("d11AffinityRefreshBtn"));
        auto *filterEdit = panel.findChild<QLineEdit *>(QStringLiteral("d11AffinityFilterEdit"));
        auto *procTable = panel.findChild<QTableWidget *>(QStringLiteral("d11AffinityProcTable"));
        auto *logicalSpin = panel.findChild<QSpinBox *>(QStringLiteral("d11AffinityLogicalCpusSpin"));
        auto *modeCombo = panel.findChild<QComboBox *>(QStringLiteral("d11AffinityModeCombo"));
        auto *targetEdit = panel.findChild<QLineEdit *>(QStringLiteral("d11AffinityTargetProcEdit"));
        auto *threadsEdit = panel.findChild<QLineEdit *>(QStringLiteral("d11AffinityThreadsEdit"));
        auto *applyBtn = panel.findChild<QPushButton *>(QStringLiteral("d11AffinityApplyBtn"));
        QVERIFY(refreshBtn && filterEdit && procTable && logicalSpin && modeCombo &&
                targetEdit && threadsEdit && applyBtn);

        // 1. affinity-list enumeration + UI filter
        refreshBtn->click();
        QCOMPARE(aff->listCalls.load(), 1);
        QCOMPARE(procTable->rowCount(), 3);

        filterEdit->setText(QStringLiteral("bench"));
        QCOMPARE(procTable->rowCount(), 1);
        filterEdit->clear();
        QCOMPARE(procTable->rowCount(), 3);

        // 2. Write gate cancel -> ZERO setProcessAffinity calls
        int confirmCalls = 0;
        panel.setConfirmHook([&confirmCalls](const QString &, const QString &) {
            ++confirmCalls;
            return false;
        });
        logicalSpin->setValue(128);
        modeCombo->setCurrentIndex(1); // ALT+E
        targetEdit->setText(QStringLiteral("bench.exe"));
        threadsEdit->setText(QStringLiteral("0 2 66"));
        applyBtn->click();
        QCOMPARE(confirmCalls, 1);
        QCOMPARE(panel.lastAffinityResult().error, -ECANCELED);
        QCOMPARE(aff->setCalls.load(), 0);

        // 3. Invalid thread mask rejected BEFORE confirmation dialog
        panel.setConfirmHook([&confirmCalls](const QString &, const QString &) {
            ++confirmCalls;
            return true;
        });
        threadsEdit->setText(QStringLiteral("0 notanumber"));
        applyBtn->click();
        QCOMPARE(confirmCalls, 1);
        QCOMPARE(panel.lastAffinityResult().error, -EINVAL);
        QCOMPARE(aff->setCalls.load(), 0);

        // 4. Confirmed ALT+E with >64 CPU ID (CPU 66 in second mask word)
        threadsEdit->setText(QStringLiteral("0 2 66"));
        applyBtn->click();
        QCOMPARE(confirmCalls, 2);
        QCOMPARE(panel.lastAffinityResult().error, 0);
        QCOMPARE(panel.lastAffinityResult().matchedProcesses, 1u);
        QCOMPARE(aff->setCalls.load(), 1);
        QVERIFY(aff->applied.count(100u) == 1u);
        QCOMPARE(static_cast<int>(aff->applied[100u].maskWords.size()), 2);
        QCOMPARE(aff->applied[100u].maskWords[0],
                 static_cast<std::uint64_t>((UINT64_C(1) << 0u) | (UINT64_C(1) << 2u)));
        QCOMPARE(aff->applied[100u].maskWords[1], static_cast<std::uint64_t>(UINT64_C(1) << 2u));

        // 5. Confirmed Dump Affinity (exempt bench.exe, apply to worker & daemon)
        modeCombo->setCurrentIndex(3);
        threadsEdit->setText(QStringLiteral("1 3"));
        applyBtn->click();
        QCOMPARE(panel.lastAffinityResult().error, 0);
        QCOMPARE(panel.lastAffinityResult().matchedProcesses, 2u);
        QCOMPARE(panel.lastAffinityResult().skippedProcesses, 1u);
        QVERIFY(aff->applied.count(200u) == 1u);
        QVERIFY(aff->applied.count(300u) == 1u);
    }

    void affinityOcWriteGateClampAndOrdering() {
        auto bus = std::make_shared<TestLowLevelBus>();
        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();
        TestOcSink sink;
        TestVrmController vrm;
        auto mmio = std::make_shared<TestAmdMmioClock>();

        R9D11UiUtilPanel panel(makeTestContext(bus, ec, aff));
        panel.setAffinityOcSink(&sink);
        panel.setVrmController(&vrm);
        panel.setAmdMmioClock(mmio);

        auto *platCombo = panel.findChild<QComboBox *>(QStringLiteral("d11OcPlatformCombo"));
        auto *curRatio = panel.findChild<QSpinBox *>(QStringLiteral("d11OcCurrentRatioSpin"));
        auto *curVcore = panel.findChild<QSpinBox *>(QStringLiteral("d11OcCurrentVcoreSpin"));
        auto *enRatio = panel.findChild<QCheckBox *>(QStringLiteral("d11OcEnableRatioCheck"));
        auto *tgtRatio = panel.findChild<QDoubleSpinBox *>(QStringLiteral("d11OcTargetRatioSpin"));
        auto *enVcore = panel.findChild<QCheckBox *>(QStringLiteral("d11OcEnableVcoreCheck"));
        auto *tgtVcore = panel.findChild<QSpinBox *>(QStringLiteral("d11OcTargetVcoreSpin"));
        auto *enBclk = panel.findChild<QCheckBox *>(QStringLiteral("d11OcEnableBclkCheck"));
        auto *tgtBclk = panel.findChild<QDoubleSpinBox *>(QStringLiteral("d11OcTargetBclkSpin"));
        auto *tr5Es = panel.findChild<QCheckBox *>(QStringLiteral("d11OcTr5EsCheck"));
        auto *hasSprBdf = panel.findChild<QCheckBox *>(QStringLiteral("d11OcHasSprBdfCheck"));
        auto *sprDev = panel.findChild<QSpinBox *>(QStringLiteral("d11OcSprDevSpin"));
        auto *ocApplyBtn = panel.findChild<QPushButton *>(QStringLiteral("d11OcApplyBtn"));
        QVERIFY(platCombo && curRatio && curVcore && enRatio && tgtRatio && enVcore &&
                tgtVcore && enBclk && tgtBclk && tr5Es && hasSprBdf && sprDev && ocApplyBtn);

        // 1. Write-gate cancel performs ZERO writes
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, -ECANCELED);
        QVERIFY(vrm.writes.empty());
        QVERIFY(sink.events.empty());

        // 2. Confirmed ADL/RPL upshift with >1850 mV -> clamped to 1850 mV, VCore BEFORE Ratio
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        platCombo->setCurrentIndex(0);
        curRatio->setValue(40);
        curVcore->setValue(1200);
        enRatio->setChecked(true);
        tgtRatio->setValue(54.0);
        enVcore->setChecked(true);
        tgtVcore->setValue(2200);
        enBclk->setChecked(false);
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, 0);
        QVERIFY(panel.lastOcResult().vcoreClamped);
        QVERIFY(panel.lastOcResult().vcoreBeforeRatio);
        QCOMPARE(panel.lastOcResult().appliedVcoreMv, 1850);
        QCOMPARE(panel.lastOcResult().appliedRatio, 54);
        QCOMPARE(static_cast<int>(vrm.writes.size()), 1);
        // D11-M4: PMBus Linear16 (exp=-9 -> round(1.850 * 512) = 947, NOT raw 1850!)
        QCOMPARE(vrm.writes[0].second, static_cast<std::uint16_t>(947u));

        // 3. Downshift -> Ratio BEFORE VCore
        tgtRatio->setValue(42.0);
        tgtVcore->setValue(1150);
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, 0);
        QVERIFY(!panel.lastOcResult().vcoreBeforeRatio);
        QCOMPARE(panel.lastOcResult().appliedRatio, 42);
        QCOMPARE(panel.lastOcResult().appliedVcoreMv, 1150);

        // 4. SPR BCLK without discovered PCI 8086:3252 BDF -> fail-closed -ENODEV, ZERO PCI writes
        platCombo->setCurrentIndex(1); // Intel SPR
        enRatio->setChecked(false);
        enVcore->setChecked(false);
        enBclk->setChecked(true);
        tgtBclk->setValue(102.5);
        hasSprBdf->setChecked(false);
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, -ENODEV);
        QVERIFY(bus->pciWrites.empty());

        // 5. SPR with discovered BDF & "BC" magic + VCore MSR 0x150 write
        bus->setPci(0u, 10u, 0u, 0x80u, 0x42432710u); // "BC" + 100.00 MHz
        hasSprBdf->setChecked(true);
        sprDev->setValue(10);
        enVcore->setChecked(true);
        tgtVcore->setValue(1300);
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, 0);
        QVERIFY(!bus->msrWrites.empty());
        QCOMPARE(static_cast<int>(bus->pciWrites.size()), 1);
        QCOMPARE(bus->pciWrites[0].value, static_cast<std::uint32_t>(0x42430000u | 10250u));

        // 6. AMD TR5 ES NULL guard (eclkMode=0 -> fail-closed -ENODEV, tr5NullGuardTriggered)
        platCombo->setCurrentIndex(2); // AMD Raphael/TR5
        tr5Es->setChecked(true);
        enRatio->setChecked(false);
        enVcore->setChecked(false);
        enBclk->setChecked(true);
        tgtBclk->setValue(101.0);
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, -ENODEV);
        QVERIFY(panel.lastOcResult().tr5NullGuardTriggered);
        QCOMPARE(mmio->setCalls, 0);

        // 7. D11-H2: AMD fractional ratio 54.25 -> 5425 MHz (2 decimals supported in spinbox)
        tr5Es->setChecked(false);
        enBclk->setChecked(false);
        enRatio->setChecked(true);
        tgtRatio->setValue(54.25);
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, 0);
        QCOMPARE(panel.lastOcResult().appliedFreqMhz, 5425);
    }

    void pfMonitorLiveMsrUnsupportedVrmAndTimer() {
        auto bus = std::make_shared<TestLowLevelBus>();
        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();

        // Seed MSR 0x19C (delta 25..35 -> 75..65 C @ TjMax 100) & MSR 0x198 (ratio 48..52)
        const unsigned cpus[4] = {0u, 2u, 4u, 6u};
        const std::uint32_t deltas[4] = {25u, 30u, 35u, 20u};
        const std::uint32_t ratios[4] = {48u, 50u, 52u, 50u};
        for (int i = 0; i < 4; ++i) {
            bus->setMsr(cpus[i], 0x19Cu, static_cast<std::uint64_t>(deltas[i]) << 16u);
            bus->setMsr(cpus[i], 0x198u, static_cast<std::uint64_t>(ratios[i]) << 8u);
        }

        R9D11UiUtilPanel panel(makeTestContext(bus, ec, aff));
        auto *pfTable = panel.findChild<QTableWidget *>(QStringLiteral("d11PfTable"));
        auto *vrmCodeSpin = panel.findChild<QSpinBox *>(QStringLiteral("d11PfVrmCodeSpin"));
        auto *chk0 = panel.findChild<QCheckBox *>(QStringLiteral("d11PfCheck0"));
        auto *pollSpin = panel.findChild<QSpinBox *>(QStringLiteral("d11PfPollMsSpin"));
        QVERIFY(pfTable && vrmCodeSpin && chk0 && pollSpin);

        QCOMPARE(panel.samplePfMonitorOnce(), 0);
        QCOMPARE(pfTable->rowCount(), 1);
        QCOMPARE(panel.pfCurveWidget()->seriesCount(), 8);
        QVERIFY(bus->msrReadCount.load() >= 8);

        const QPixmap pfShot = panel.pfCurveWidget()->grab();
        QVERIFY(!pfShot.isNull());
        QVERIFY(panel.pfCurveWidget()->paintCount() >= 1u);

        // Channel checkbox updates model visibility
        chk0->setChecked(false);
        QVERIFY(!panel.pfModel().checkboxChecked(0u));
        chk0->setChecked(true);
        QVERIFY(panel.pfModel().checkboxChecked(0u));

        // Unsupported VRM code 0 MUST fail cleanly with -ENODEV (NEVER exit(0)!)
        vrmCodeSpin->setValue(0);
        QCOMPARE(panel.samplePfMonitorOnce(), -ENODEV);
        QVERIFY(panel.statusText().contains(QStringLiteral("VRM not supported")));
        QVERIFY(!panel.pfTimer()->isActive());

        // Optional user-started timer (OFF by default) starts & stops cleanly
        vrmCodeSpin->setValue(5);
        pollSpin->setValue(100);
        const int rowsBefore = pfTable->rowCount();
        panel.startPfPolling();
        QVERIFY(panel.pfTimer()->isActive());
        QTRY_VERIFY_WITH_TIMEOUT(pfTable->rowCount() >= rowsBefore + 2, 1500);
        panel.stopPfPolling();
        QVERIFY(!panel.pfTimer()->isActive());
    }

    void vclampMonitorLiveEcAndOfflineBytes() {
        auto bus = std::make_shared<TestLowLevelBus>();
        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();

        // EC Bank 3: 0x36/37=224 (1400 mV), 0x38/39=200 (1250 mV), 0x3A/3B=144 (900 mV)
        ec->setByte(3u, 0x36u, 0x00u);
        ec->setByte(3u, 0x37u, 0xE0u);
        ec->setByte(3u, 0x38u, 0x00u);
        ec->setByte(3u, 0x39u, 0xC8u);
        ec->setByte(3u, 0x3au, 0x00u);
        ec->setByte(3u, 0x3bu, 0x90u);

        R9D11UiUtilPanel panel(makeTestContext(bus, ec, aff));
        auto *isAmd = panel.findChild<QCheckBox *>(QStringLiteral("d11VClampIsAmdCheck"));
        auto *boardEdit = panel.findChild<QLineEdit *>(QStringLiteral("d11VClampBoardProductEdit"));
        auto *sioSpin = panel.findChild<QDoubleSpinBox *>(QStringLiteral("d11VClampSioVcoreMvSpin"));
        QVERIFY(isAmd && boardEdit && sioSpin);

        // 1. Intel live EC read: VMax=1250 mV, VMin=900 mV, 1.11x applied unconditionally
        isAmd->setChecked(false);
        boardEdit->setText(QStringLiteral("Z790"));
        sioSpin->setValue(1000.0);
        QCOMPARE(panel.evaluateVClampLive(), 0);
        QVERIFY(std::fabs(panel.lastVClampCurves().vMaxBaselineMv - 1250.0) < 1e-6);
        QVERIFY(std::fabs(panel.lastVClampCurves().vMinBaselineMv - 900.0) < 1e-6);
        QVERIFY(panel.lastVClampSample().applied111Multiplier);
        QVERIFY(std::fabs(panel.lastVClampSample().voltageMv - 1110.0) < 1e-6);
        QVERIFY(panel.lastVClampSample().zone == R84VClampZone::WithinRange);
        QCOMPARE(panel.vclampCurveWidget()->seriesCount(), 3);

        // 2. AMD non-670 board -> NO 1.11x; VMax=1400 mV, VMin=1250 mV
        isAmd->setChecked(true);
        boardEdit->setText(QStringLiteral("B650"));
        sioSpin->setValue(1300.0);
        QCOMPARE(panel.evaluateVClampLive(), 0);
        QVERIFY(std::fabs(panel.lastVClampCurves().vMaxBaselineMv - 1400.0) < 1e-6);
        QVERIFY(std::fabs(panel.lastVClampCurves().vMinBaselineMv - 1250.0) < 1e-6);
        QVERIFY(!panel.lastVClampSample().applied111Multiplier);
        QVERIFY(std::fabs(panel.lastVClampSample().voltageMv - 1300.0) < 1e-6);

        // 3. AMD "670" board -> 1.11x applied (1300 * 1.11 = 1443 mV > 1400 -> AboveVMax!)
        boardEdit->setText(QStringLiteral("X670E"));
        QCOMPARE(panel.evaluateVClampOffline(), 0);
        QVERIFY(panel.lastVClampSample().applied111Multiplier);
        QVERIFY(panel.lastVClampSample().zone == R84VClampZone::AboveVMax);
    }

    void intelTempFreqMsrAndOfflineCapture() {
        auto bus = std::make_shared<TestLowLevelBus>();
        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();

        // 4 physical cores: logical CPUs 0, 2, 4, 6
        // Deltas 20, 25, 30, 15 @ TjMax 100 -> 80, 75, 70, 85 (avg 77, max 85)
        // Ratios 50, 52, 48, 50 @ BCLK 102.0 -> avg 5100, min 4896, max 5304
        const unsigned cpus[4] = {0u, 2u, 4u, 6u};
        const std::uint32_t deltas[4] = {20u, 25u, 30u, 15u};
        const std::uint32_t ratios[4] = {50u, 52u, 48u, 50u};
        for (int i = 0; i < 4; ++i) {
            bus->setMsr(cpus[i], 0x19Cu, static_cast<std::uint64_t>(deltas[i]) << 16u);
            bus->setMsr(cpus[i], 0x198u, static_cast<std::uint64_t>(ratios[i]) << 8u);
        }

        R9D11UiUtilPanel panel(makeTestContext(bus, ec, aff));
        auto *coresEdit = panel.findChild<QLineEdit *>(QStringLiteral("d11IntelCoresEdit"));
        auto *bclkSpin = panel.findChild<QDoubleSpinBox *>(QStringLiteral("d11IntelBclkSpin"));
        auto *arlCheck = panel.findChild<QCheckBox *>(QStringLiteral("d11IntelArlNvlCheck"));
        auto *granEdit = panel.findChild<QLineEdit *>(QStringLiteral("d11IntelGranularEdit"));
        auto *sendExportBtn = panel.findChild<QPushButton *>(QStringLiteral("d11IntelSendToExportBtn"));
        auto *exportTable = panel.findChild<QTableWidget *>(QStringLiteral("d11PlotDataTable"));
        QVERIFY(coresEdit && bclkSpin && arlCheck && granEdit && sendExportBtn && exportTable);

        // 1. Live Intel Temp/Freq with real BCLK 102.0 MHz + ARL/NVL granular offset
        coresEdit->setText(QStringLiteral("0 2 4 6"));
        bclkSpin->setValue(102.0);
        arlCheck->setChecked(true);
        granEdit->setText(QStringLiteral("20 20 20 20")); // -0.20 ratio -> 49.8 * 102 = 5079.6 MHz
        QCOMPARE(panel.sampleIntelTempFreqOnce(), 0);
        QCOMPARE(panel.lastIntelTempResult().msrUsed, static_cast<std::uint32_t>(0x19Cu));
        QCOMPARE(panel.lastIntelTempResult().maskUsed, static_cast<std::uint32_t>(0x7Fu));
        QCOMPARE(panel.lastIntelTempResult().avgTempC, 77);
        QCOMPARE(panel.lastIntelTempResult().maxTempC, 85);
        QVERIFY(std::fabs(panel.lastIntelMinMaxFreqResult().avgMhz - 5100.0) < 1e-6);
        QVERIFY(std::fabs(panel.lastIntelMinMaxFreqResult().minMhz - 4896.0) < 1e-6);
        QVERIFY(std::fabs(panel.lastIntelMinMaxFreqResult().maxMhz - 5304.0) < 1e-6);
        QVERIFY(std::fabs(panel.lastIntelAvgFreqResult().exactAvgMhz - 5079.6) < 1e-6);

        // 2. Sync Intel Temp/Freq samples into Plot Export tab
        sendExportBtn->click();
        QCOMPARE(panel.tabs()->currentIndex(), 1);
        QVERIFY(exportTable->rowCount() >= 4);

        // 3. Empty core list rejected with -EINVAL (zero MSR reads, no divide-by-zero)
        const int readsBefore = bus->msrReadCount.load();
        coresEdit->clear();
        QCOMPARE(panel.sampleIntelTempFreqOnce(), -EINVAL);
        QCOMPARE(bus->msrReadCount.load(), readsBefore);

        // 4. Offline S07 capture JSON decode & malformed JSON rejection
        const QString fontCapture = QStringLiteral(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s07-font-control\","
            "\"pci_vendor\":32902,\"inputs\":{\"mode\":\"safe\",\"initial_point_size\":10,"
            "\"point_size_text\":\"13\",\"clamp\":false}}");
        QVERIFY(panel.loadOfflineCaptureJson(fontCapture));
        QCOMPARE(panel.lastCaptureResult().error, 0);
        QCOMPARE(QString::fromStdString(panel.lastCaptureResult().panel),
                 QStringLiteral("FontControlWidget"));

        QVERIFY(!panel.loadOfflineCaptureJson(QStringLiteral("{bad json")));
        QVERIFY(panel.lastCaptureResult().error != 0);
    }

    void vclampHostAutoDetectAndDmiBoard() {
        QTemporaryDir sysTmp;
        QVERIFY(sysTmp.isValid());
        const QString dmiDir = sysTmp.path() + QStringLiteral("/class/dmi/id");
        QVERIFY(QDir().mkpath(dmiDir));
        {
            QFile f(dmiDir + QStringLiteral("/board_name"));
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write("ProArt X870E-CREATOR WIFI\n");
        }

        auto bus = std::make_shared<TestLowLevelBus>();
        bus->setPci(0u, 0u, 0u, 0x00u, 0x14d81022u);
        auto ec = std::make_shared<TestEcTransport>();
        ec->setByte(3u, 0x36u, 0x01u);
        ec->setByte(3u, 0x37u, 0xE0u); // 3000 mV (AMD VMax)
        ec->setByte(3u, 0x38u, 0x00u);
        ec->setByte(3u, 0x39u, 0xC8u); // 1250 mV (AMD VMin / Intel VMax)
        ec->setByte(3u, 0x3au, 0x00u);
        ec->setByte(3u, 0x3bu, 0x90u); // 900 mV (Intel VMin)
        auto aff = std::make_shared<TestAffinityBackend>();

        // ZERO hardware I/O in constructor
        R9D11UiUtilPanel panel(makeTestContext(bus, ec, aff));
        QCOMPARE(bus->ioCount.load(), 0);
        QCOMPARE(ec->readCount.load(), 0);
        panel.setDmiSysRootForTest(sysTmp.path().toStdString());

        auto *isAmd = panel.findChild<QCheckBox *>(QStringLiteral("d11VClampIsAmdCheck"));
        auto *boardEdit = panel.findChild<QLineEdit *>(QStringLiteral("d11VClampBoardProductEdit"));
        auto *sioSpin = panel.findChild<QDoubleSpinBox *>(QStringLiteral("d11VClampSioVcoreMvSpin"));
        auto *detectBtn = panel.findChild<QPushButton *>(QStringLiteral("d11VClampDetectHostBtn"));
        QVERIFY(isAmd && boardEdit && sioSpin && detectBtn);

        // Live evaluate auto-detects AMD + DMI board name under QSignalBlocker
        sioSpin->setValue(1300.0);
        QCOMPARE(panel.evaluateVClampLive(), 0);
        QVERIFY(isAmd->isChecked());
        QCOMPARE(boardEdit->text(), QStringLiteral("ProArt X870E-CREATOR WIFI"));
        QVERIFY(std::fabs(panel.lastVClampCurves().vMaxBaselineMv - 3000.0) < 1e-6);
        QVERIFY(!panel.lastVClampSample().applied111Multiplier);
        QVERIFY(std::fabs(panel.lastVClampSample().voltageMv - 1300.0) < 1e-6);

        // Explicit user overrides must NOT be clobbered by subsequent evaluateVClampLive()
        isAmd->setChecked(false);
        boardEdit->setText(QStringLiteral("ManualZ790"));
        QCOMPARE(panel.evaluateVClampLive(), 0);
        QVERIFY(!isAmd->isChecked());
        QCOMPARE(boardEdit->text(), QStringLiteral("ManualZ790"));
        QVERIFY(std::fabs(panel.lastVClampCurves().vMaxBaselineMv - 1250.0) < 1e-6);

        // Clicking "Detect Host" explicitly restores auto-detected AMD + DMI board name
        detectBtn->click();
        QVERIFY(isAmd->isChecked());
        QCOMPARE(boardEdit->text(), QStringLiteral("ProArt X870E-CREATOR WIFI"));
    }

    void pfMonitorCrossVendorAmdAndUnsupported() {
        auto bus = std::make_shared<TestLowLevelBus>();
        bus->setVendorString("AuthenticAMD");
        bus->setCpuId(0u, 1u, 0x00B40F40u, 0u, 0u, 0u); // Zen 5 Family 0x1A
        bus->setPci(0u, 0u, 0u, 0x00u, 0x14d81022u);
        bus->setMsr(0u, 0xC0010293u, UINT64_C(0x00000040002f844c)); // 5500 MHz
        bus->setMsr(8u, 0xC0010293u, UINT64_C(0x00000040002f8410)); // 5200 MHz
        bus->setSmn(0x00059800u, 512u << 21u); // 64.0 C

        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();

        R9D11UiUtilPanel panel(makeTestContext(bus, ec, aff));
        QCOMPARE(bus->ioCount.load(), 0);

        auto *liveChk = panel.findChild<QCheckBox *>(QStringLiteral("d11PfUseLiveMsrCheck"));
        auto *coresEdit = panel.findChild<QLineEdit *>(QStringLiteral("d11PfCoresEdit"));
        auto *pfTable = panel.findChild<QTableWidget *>(QStringLiteral("d11PfTable"));
        QVERIFY(liveChk && coresEdit && pfTable);
        QCOMPARE(liveChk->text(), QStringLiteral("Read Live CPU MSR/Telemetry"));

        coresEdit->setText(QStringLiteral("0 8"));
        QCOMPARE(panel.samplePfMonitorOnce(), 0);
        QCOMPARE(pfTable->rowCount(), 1);
        QCOMPARE(panel.pfCurveWidget()->seriesCount(), 8);
        QVERIFY(panel.lastPfTelemetryResult().vendor == R84PfCpuVendor::Amd);
        QVERIFY(panel.lastPfTelemetryResult().isZen5);
        QVERIFY(panel.lastPfTelemetryResult().tempAvailable);
        QCOMPARE(QString::fromStdString(panel.lastPfTelemetryResult().tempSource),
                 QStringLiteral("amd_smn_tctl"));
        QVERIFY(std::fabs(panel.lastPfTelemetryResult().avgFreqMhz - 5350.0) < 1e-6);
        QVERIFY(std::fabs(panel.lastPfTelemetryResult().avgTempC - 64.0) < 1e-6);
        for (std::size_t i = 0; i < bus->msrReads.size(); ++i) {
            QVERIFY(bus->msrReads[i].second != 0x19Cu);
            QVERIFY(bus->msrReads[i].second != 0x1B1u);
            QVERIFY(bus->msrReads[i].second != 0x198u);
        }

        // Unsupported vendor -> -ENODEV, timer stopped, 0 MSR reads
        auto unsupBus = std::make_shared<TestLowLevelBus>();
        unsupBus->setVendorString("HygonGenuine");
        R9D11UiUtilPanel unsupPanel(makeTestContext(unsupBus, ec, aff));
        QCOMPARE(unsupPanel.samplePfMonitorOnce(), -ENODEV);
        QVERIFY(!unsupPanel.pfTimer()->isActive());
        QCOMPARE(unsupBus->msrReadCount.load(), 0);
    }

    void intelOnlyLiveGuardsRefuseAmdHost() {
        auto amdBus = std::make_shared<TestLowLevelBus>();
        amdBus->setVendorString("AuthenticAMD");
        amdBus->setPci(0u, 0u, 0u, 0x00u, 0x14d81022u);
        amdBus->setPci(0u, 10u, 0u, 0x80u, 0x42432710u);
        amdBus->setMsr(0u, 0x19Cu, UINT64_C(20) << 16u);
        amdBus->setMsr(0u, 0x198u, UINT64_C(50) << 8u);

        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();
        TestOcSink sink;
        TestVrmController vrm;
        auto mmio = std::make_shared<TestAmdMmioClock>();

        R9D11UiUtilPanel panel(makeTestContext(amdBus, ec, aff));
        QCOMPARE(amdBus->ioCount.load(), 0); // ZERO ctor I/O!
        panel.setAffinityOcSink(&sink);
        panel.setVrmController(&vrm);
        panel.setAmdMmioClock(mmio);

        // 1. Intel Temp/Freq refused on AMD with -ENODEV and 0 MSR reads
        QCOMPARE(panel.sampleIntelTempFreqOnce(), -ENODEV);
        QCOMPARE(panel.lastIntelTempResult().error, -ENODEV);
        QCOMPARE(amdBus->msrReadCount.load(), 0);
        QVERIFY(!panel.intelTimer()->isActive());

        // 2. Affinity OC cancel on Intel platform performs ZERO bus I/O (including 0 CPUID!)
        auto *platCombo = panel.findChild<QComboBox *>(QStringLiteral("d11OcPlatformCombo"));
        auto *enRatio = panel.findChild<QCheckBox *>(QStringLiteral("d11OcEnableRatioCheck"));
        auto *tgtRatio = panel.findChild<QDoubleSpinBox *>(QStringLiteral("d11OcTargetRatioSpin"));
        auto *enVcore = panel.findChild<QCheckBox *>(QStringLiteral("d11OcEnableVcoreCheck"));
        auto *enBclk = panel.findChild<QCheckBox *>(QStringLiteral("d11OcEnableBclkCheck"));
        auto *hasSprBdf = panel.findChild<QCheckBox *>(QStringLiteral("d11OcHasSprBdfCheck"));
        auto *sprDev = panel.findChild<QSpinBox *>(QStringLiteral("d11OcSprDevSpin"));
        auto *ocApplyBtn = panel.findChild<QPushButton *>(QStringLiteral("d11OcApplyBtn"));
        QVERIFY(platCombo && enRatio && tgtRatio && enVcore && enBclk && hasSprBdf && sprDev && ocApplyBtn);

        const int ioBeforeCancel = amdBus->ioCount.load();
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        platCombo->setCurrentIndex(0); // Intel ADL/RPL
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, -ECANCELED);
        QCOMPARE(amdBus->ioCount.load(), ioBeforeCancel);

        // 3. Confirmed Intel ADL/RPL & Intel SPR refused on AMD with -ENODEV & 0 HW/VRM/sink writes
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, -ENODEV);
        QVERIFY(vrm.writes.empty() && sink.events.empty() &&
                amdBus->msrWrites.empty() && amdBus->pciWrites.empty());

        platCombo->setCurrentIndex(1); // Intel SPR
        hasSprBdf->setChecked(true);
        sprDev->setValue(10);
        enBclk->setChecked(true);
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, -ENODEV);
        QVERIFY(vrm.writes.empty() && sink.events.empty() &&
                amdBus->msrWrites.empty() && amdBus->pciWrites.empty());

        // 4. AMD Raphael/TR5 platform on AMD host succeeds cleanly
        platCombo->setCurrentIndex(2); // AMD Raphael/TR5
        enBclk->setChecked(false);
        enVcore->setChecked(false);
        enRatio->setChecked(true);
        tgtRatio->setValue(54.25);
        ocApplyBtn->click();
        QCOMPARE(panel.lastOcResult().error, 0);
        QCOMPARE(panel.lastOcResult().appliedFreqMhz, 5425);
    }

    void pfMonitorLiveUnprobedManualAndProbeVrm() {
        class TestPfSmbus final : public R8SmbusI2cTransport {
        public:
            bool present2206 = false;
            std::atomic<int> probeCount{0};

            R8BusProbeStatus probeAddress(std::uint8_t address, R8BusStatus *diag) override {
                ++probeCount;
                if (diag) *diag = R8BusStatus{};
                return (present2206 && address == 0x86u)
                           ? R8BusProbeStatus::Hit
                           : R8BusProbeStatus::Miss;
            }
            int readByte(std::uint8_t address, std::uint8_t command,
                         std::uint8_t &out, R8BusStatus *diag) override {
                if (diag) *diag = R8BusStatus{};
                out = 0u;
                if (!present2206 || address != 0x86u) return -ENODEV;
                if (command == 0x20u) { out = 0x17u; return 0; }
                return -ENOTSUP;
            }
            int writeByte(std::uint8_t address, std::uint8_t, std::uint8_t, R8BusStatus *diag) override {
                if (diag) *diag = R8BusStatus{};
                return (present2206 && address == 0x86u) ? 0 : -ENODEV;
            }
            int readWord(std::uint8_t address, std::uint8_t command,
                         std::uint16_t &out, R8BusStatus *diag) override {
                if (diag) *diag = R8BusStatus{};
                out = 0u;
                if (!present2206 || address != 0x86u) return -ENODEV;
                if (command == 0x8bu) { out = 0x02A0u; return 0; } // 1312.5 mV
                if (command == 0x96u) { out = 0x1891u; return 0; } // 290.0 W
                if (command == 0x8du) { out = 0x003Du; return 0; } // 61.0 C
                return -ENOENT;
            }
            int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override {
                return -EPERM;
            }
            int readBlock(std::uint8_t address, const std::uint8_t *cmd, std::size_t cmdLen,
                          std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
                if (diag) *diag = R8BusStatus{};
                if (!present2206 || address != 0x86u || !cmd || cmdLen != 1u || !out || outLen == 0u) {
                    return -ENODEV;
                }
                if (cmd[0] == 0x99u) { out[0] = 0x02u; return 0; }
                return -ENOENT;
            }
            int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                           const std::uint8_t *, std::size_t, R8BusStatus *) override {
                return -EPERM;
            }
            int resetController() override { return 0; }
        };

        // Offline panel defaults: Manual VRM Input = true, Probe Live VRM = false, ZERO I/O
        {
            R9PanelLiveContext offlineCtx;
            offlineCtx.suppressDialogs = true;
            R9D11UiUtilPanel offlinePanel(offlineCtx);
            auto *manualChk = offlinePanel.findChild<QCheckBox *>(QStringLiteral("d11PfManualVrmCheck"));
            auto *probeChk = offlinePanel.findChild<QCheckBox *>(QStringLiteral("d11PfProbeLiveVrmCheck"));
            auto *liveChk = offlinePanel.findChild<QCheckBox *>(QStringLiteral("d11PfUseLiveMsrCheck"));
            QVERIFY(manualChk && probeChk && liveChk);
            QVERIFY(!liveChk->isChecked());
            QVERIFY(manualChk->isChecked());
            QVERIFY(!probeChk->isChecked());
        }

        auto bus = std::make_shared<TestLowLevelBus>();
        const unsigned cpus[4] = {0u, 2u, 4u, 6u};
        for (int i = 0; i < 4; ++i) {
            bus->setMsr(cpus[i], 0x19Cu, static_cast<std::uint64_t>(25u) << 16u);
            bus->setMsr(cpus[i], 0x198u, static_cast<std::uint64_t>(50u) << 8u);
        }
        auto ec = std::make_shared<TestEcTransport>();
        auto aff = std::make_shared<TestAffinityBackend>();
        auto smbus = std::make_shared<TestPfSmbus>();

        R9PanelLiveContext ctx = makeTestContext(bus, ec, aff);
        ctx.transports.ecSmbus = smbus;
        R9D11UiUtilPanel panel(ctx);

        // ZERO ctor I/O!
        QCOMPARE(bus->ioCount.load(), 0);
        QCOMPARE(ec->readCount.load(), 0);
        QCOMPARE(smbus->probeCount.load(), 0);

        auto *liveChk = panel.findChild<QCheckBox *>(QStringLiteral("d11PfUseLiveMsrCheck"));
        auto *manualChk = panel.findChild<QCheckBox *>(QStringLiteral("d11PfManualVrmCheck"));
        auto *probeChk = panel.findChild<QCheckBox *>(QStringLiteral("d11PfProbeLiveVrmCheck"));
        auto *vrmCodeSpin = panel.findChild<QSpinBox *>(QStringLiteral("d11PfVrmCodeSpin"));
        auto *vrmVoltSpin = panel.findChild<QDoubleSpinBox *>(QStringLiteral("d11PfVrmVoltSpin"));
        auto *vrmPowerSpin = panel.findChild<QDoubleSpinBox *>(QStringLiteral("d11PfVrmPowerSpin"));
        auto *vrmTempSpin = panel.findChild<QDoubleSpinBox *>(QStringLiteral("d11PfVrmTempSpin"));
        auto *pfTable = panel.findChild<QTableWidget *>(QStringLiteral("d11PfTable"));
        auto *pfTooltip = panel.findChild<QLabel *>(QStringLiteral("d11PfTooltipLabel"));
        QVERIFY(liveChk && manualChk && probeChk && vrmCodeSpin &&
                vrmVoltSpin && vrmPowerSpin && vrmTempSpin && pfTable && pfTooltip);

        QVERIFY(liveChk->isChecked());
        QVERIFY(!manualChk->isChecked());
        QVERIFY(!probeChk->isChecked());

        // 1. Live unprobed: V/P/T table cells MUST show "N/A (VRM unprobed)" (NEVER 1250.0 / 145.0 / 54.0!)
        QCOMPARE(panel.samplePfMonitorOnce(), 0);
        QCOMPARE(pfTable->rowCount(), 1);
        QCOMPARE(smbus->probeCount.load(), 0);
        QVERIFY(!panel.lastPfVrmReading().vrmAvailable);
        QCOMPARE(QString::fromStdString(panel.lastPfVrmReading().vrmSource), QStringLiteral("unavailable"));
        QCOMPARE(pfTable->item(0, 1)->text(), QStringLiteral("unavailable"));
        QCOMPARE(pfTable->item(0, 2)->text(), QStringLiteral("N/A (VRM unprobed)"));
        QCOMPARE(pfTable->item(0, 3)->text(), QStringLiteral("N/A (VRM unprobed)"));
        QCOMPARE(pfTable->item(0, 4)->text(), QStringLiteral("N/A (VRM unprobed)"));
        QVERIFY(pfTooltip->text().contains(QStringLiteral("N/A (VRM unprobed)")));
        QCOMPARE(pfTable->item(0, 5)->text(), QStringLiteral("5000.0"));

        // 2. Live + Probe Live VRM (miss -> "N/A (VRM unavailable)", rc == 0)
        probeChk->setChecked(true);
        QCOMPARE(panel.samplePfMonitorOnce(), 0);
        QVERIFY(smbus->probeCount.load() > 0);
        QVERIFY(!panel.lastPfVrmReading().vrmAvailable);
        QCOMPARE(QString::fromStdString(panel.lastPfVrmReading().vrmSource), QStringLiteral("probe_unavailable"));
        QCOMPARE(pfTable->item(1, 2)->text(), QStringLiteral("N/A (VRM unavailable)"));

        // 3. Live + Probe Live VRM (hit -> VRM2206 1312.5 mV / 290.0 W / 61.0 C)
        smbus->present2206 = true;
        QCOMPARE(panel.samplePfMonitorOnce(), 0);
        QVERIFY(panel.lastPfVrmReading().vrmAvailable);
        QCOMPARE(QString::fromStdString(panel.lastPfVrmReading().vrmSource), QStringLiteral("live_vrm"));
        QCOMPARE(pfTable->item(2, 1)->text(), QStringLiteral("vrm2206"));
        QCOMPARE(pfTable->item(2, 2)->text(), QStringLiteral("1312.5"));
        QCOMPARE(pfTable->item(2, 3)->text(), QStringLiteral("290.0"));
        QCOMPARE(pfTable->item(2, 4)->text(), QStringLiteral("61.0"));

        // 4. Live + Manual VRM Input -> uses explicit spinbox readings
        probeChk->setChecked(false);
        manualChk->setChecked(true);
        vrmCodeSpin->setValue(4);
        vrmVoltSpin->setValue(1310.0);
        vrmPowerSpin->setValue(480.0);
        vrmTempSpin->setValue(72.0);
        QCOMPARE(panel.samplePfMonitorOnce(), 0);
        QVERIFY(panel.lastPfVrmReading().vrmAvailable);
        QCOMPARE(QString::fromStdString(panel.lastPfVrmReading().vrmSource), QStringLiteral("manual"));
        QCOMPARE(pfTable->item(3, 1)->text(), QStringLiteral("vrm2971"));
        QCOMPARE(pfTable->item(3, 2)->text(), QStringLiteral("1310.0"));
        QCOMPARE(pfTable->item(3, 3)->text(), QStringLiteral("480.0"));
        QCOMPARE(pfTable->item(3, 4)->text(), QStringLiteral("72.0"));

        // 5. VRM code 0 check remains FIRST (-ENODEV) even when live & unprobed
        manualChk->setChecked(false);
        vrmCodeSpin->setValue(0);
        QCOMPARE(panel.samplePfMonitorOnce(), -ENODEV);
        QVERIFY(panel.statusText().contains(QStringLiteral("VRM not supported")));
    }
};

QTEST_MAIN(R9D11GuiTest)
#include "r9_d11_gui_test.moc"
