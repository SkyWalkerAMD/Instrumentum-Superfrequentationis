// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d08_xoc_pm_widget.h"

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
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::core::r84_s04b;
using namespace octool::gui;

namespace {

class GuiTestClock final : public R8Clock {
public:
    std::uint64_t nowUs() const override { return now_; }
    int delayUs(std::uint32_t us) override {
        now_ += us;
        delays.push_back(us);
        return 0;
    }
    std::vector<std::uint32_t> delays;
private:
    std::uint64_t now_ = 0;
};

struct TestMsrWrite {
    unsigned cpu;
    std::uint32_t reg;
    std::uint64_t value;
};

struct TestOcmbReply {
    unsigned busyPolls;
    std::uint8_t statusByte;
    std::uint32_t data;
    bool hangForever;
    TestOcmbReply(unsigned bp = 0u, std::uint8_t st = 0u,
                  std::uint32_t d = 0u, bool hang = false)
        : busyPolls(bp), statusByte(st), data(d), hangForever(hang) {}
};

class GuiMockBus final : public R8LowLevelBus {
public:
    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { ++totalOps; ++nonCpuidOps; out = 0; return -ENOTSUP; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { ++totalOps; ++nonCpuidOps; return -ENOTSUP; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { ++totalOps; ++nonCpuidOps; out = 0; return -ENOTSUP; }
    int ecWrite(std::uint8_t, std::uint8_t) override { ++totalOps; ++nonCpuidOps; return -ENOTSUP; }
    int memRead(std::uint64_t, int, std::uint64_t &out) override { ++totalOps; ++nonCpuidOps; out = 0; return -ENOTSUP; }
    int memWrite(std::uint64_t, int, std::uint64_t) override { ++totalOps; ++nonCpuidOps; return -ENOTSUP; }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        ++totalOps;
        ++nonCpuidOps;
        out = 0;
        return -ENOTSUP;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        ++totalOps;
        ++nonCpuidOps;
        return -ENOTSUP;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        ++totalOps;
        ++nonCpuidOps;
        ++msrReads;
        msrReadRegs.push_back(reg);
        out = 0;
        if (reg == kMsrOcMailbox) {
            ++ocmbReads;
            if (activeOcmb_.hangForever) {
                out = (static_cast<std::uint64_t>(0x80000000u) << 32) | activeOcmb_.data;
                return 0;
            }
            if (activeBusy_ > 0u) {
                --activeBusy_;
                out = (static_cast<std::uint64_t>(0x80000000u) << 32) | activeOcmb_.data;
                return 0;
            }
            out = (static_cast<std::uint64_t>(activeOcmb_.statusByte) << 32) | activeOcmb_.data;
            return 0;
        }
        const auto it = msrs.find(std::make_pair(cpu, reg));
        if (it != msrs.end()) {
            out = it->second;
            return 0;
        }
        const auto it0 = msrs.find(std::make_pair(0u, reg));
        if (it0 != msrs.end()) {
            out = it0->second;
            return 0;
        }
        return 0;
    }

    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        ++totalOps;
        ++nonCpuidOps;
        ++msrWrites;
        writes.push_back(TestMsrWrite{cpu, reg, value});
        if (reg == kMsrOcMailbox) {
            ocmbWrites.push_back(TestMsrWrite{cpu, reg, value});
            const std::uint32_t cmd = static_cast<std::uint32_t>(value >> 32);
            const std::uint32_t data = static_cast<std::uint32_t>(value & 0xffffffffu);
            if (!ocmbQueue.empty()) {
                activeOcmb_ = ocmbQueue.front();
                ocmbQueue.pop_front();
                activeBusy_ = activeOcmb_.busyPolls;
                return 0;
            }
            const auto it = ocmbByCmd.find(cmd);
            if (it != ocmbByCmd.end()) {
                activeOcmb_ = it->second;
                activeBusy_ = activeOcmb_.busyPolls;
                return 0;
            }
            activeOcmb_ = TestOcmbReply(0u, 0u, data, false);
            activeBusy_ = 0u;
            return 0;
        }
        msrs[std::make_pair(cpu, reg)] = value;
        return 0;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++totalOps;
        if (leaf == 0u) return cpuidLeaf0;
        if (leaf == 1u) return cpuidLeaf1;
        return CpuIdReply();
    }

    R8Clock &clock() override { return clk; }

    void setAmdCpuid() {
        cpuidLeaf0 = CpuIdReply();
        cpuidLeaf1 = CpuIdReply();
        cpuidLeaf0.error = 0;
        cpuidLeaf0.words[0] = 0x10u;
        cpuidLeaf0.words[1] = 0x68747541u; // "Auth"
        cpuidLeaf0.words[3] = 0x69746e65u; // "enti"
        cpuidLeaf0.words[2] = 0x444d4163u; // "cAMD"
    }

    void setIntelCpuid() {
        cpuidLeaf0 = CpuIdReply();
        cpuidLeaf1 = CpuIdReply();
        cpuidLeaf0.error = 0;
        cpuidLeaf0.words[0] = 0x20u;
        cpuidLeaf0.words[1] = 0x756e6547u; // "Genu"
        cpuidLeaf0.words[3] = 0x49656e69u; // "ineI"
        cpuidLeaf0.words[2] = 0x6c65746eu; // "ntel"
    }

    void setIntelCpuidLeaf1(std::uint32_t leaf1Eax) {
        setIntelCpuid();
        cpuidLeaf1.error = 0;
        cpuidLeaf1.words[0] = leaf1Eax;
    }

    void setMsr(unsigned cpu, std::uint32_t reg, std::uint64_t val) {
        msrs[std::make_pair(cpu, reg)] = val;
    }

    std::uint64_t getMsr(unsigned cpu, std::uint32_t reg) const {
        const auto it = msrs.find(std::make_pair(cpu, reg));
        return (it != msrs.end()) ? it->second : 0ULL;
    }

    void clearCounters() {
        totalOps = 0u;
        nonCpuidOps = 0u;
        msrReads = 0u;
        msrWrites = 0u;
        ocmbReads = 0u;
        msrReadRegs.clear();
        writes.clear();
        ocmbWrites.clear();
        clk.delays.clear();
    }

    GuiTestClock clk;
    CpuIdReply cpuidLeaf0;
    CpuIdReply cpuidLeaf1;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs;
    std::vector<std::uint32_t> msrReadRegs;
    std::vector<TestMsrWrite> writes;
    std::vector<TestMsrWrite> ocmbWrites;
    std::deque<TestOcmbReply> ocmbQueue;
    std::map<std::uint32_t, TestOcmbReply> ocmbByCmd;
    unsigned totalOps = 0u;
    unsigned nonCpuidOps = 0u;
    unsigned msrReads = 0u;
    unsigned msrWrites = 0u;
    unsigned ocmbReads = 0u;

private:
    TestOcmbReply activeOcmb_;
    unsigned activeBusy_ = 0u;
};

class GuiMockVrm final : public R8VrmController {
public:
    R8VrmFamily family() const override { return R8VrmFamily::Vrm1356; }
    std::uint8_t address() const override { return 0x40u; }
    int setLoopOrPage(std::uint8_t) override { return 0; }
    R8VrmTransferResult readWord(std::uint16_t reg) override {
        ++readCount;
        R8VrmTransferResult r;
        r.rawValue = regs[reg];
        return r;
    }
    R8VrmTransferResult writeWord(std::uint16_t reg, std::uint16_t value) override {
        R8VrmTransferResult r;
        r.writeAttempted = true;
        r.rawValue = value;
        regs[reg] = value;
        writeHistory.push_back(std::make_pair(reg, value));
        return r;
    }
    R8VrmTransferResult readDword(std::uint16_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeDword(std::uint16_t, std::uint32_t) override { return R8VrmTransferResult(); }
    R8VrmTransferResult disableOcp(unsigned) override { return R8VrmTransferResult(); }
    R8VrmTransferResult writeSvidCmd(std::uint8_t, std::uint8_t, std::uint32_t) override {
        return R8VrmTransferResult();
    }

    unsigned readCount = 0u;
    std::map<std::uint16_t, std::uint16_t> regs;
    std::vector<std::pair<std::uint16_t, std::uint16_t> > writeHistory;
};

class GuiMockEc final : public R8EcTransport {
public:
    int readEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t &out) override { out = 0u; return 0; }
    int writeEcRamByte(std::uint8_t, std::uint8_t, std::uint8_t) override { return 0; }
    int readEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t &out) override { out = 0u; return 0; }
    int writeEcRamWord(std::uint8_t, std::uint8_t, std::uint16_t) override { return 0; }
    int stopEc() override { ++stopCalls; return 0; }
    int startEc() override { ++startCalls; return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }

    unsigned stopCalls = 0u;
    unsigned startCalls = 0u;
};

class GuiMockSmbus final : public R8SmbusI2cTransport {
public:
    struct ByteWrite {
        std::uint8_t addr;
        std::uint8_t cmd;
        std::uint8_t val;
    };
    struct WordWrite {
        std::uint8_t addr;
        std::uint8_t page;
        std::uint8_t cmd;
        std::uint16_t val;
    };
    static std::uint32_t wordKey(std::uint8_t addr, std::uint8_t page, std::uint8_t cmd) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) |
               static_cast<std::uint32_t>(cmd);
    }
    std::uint8_t curPage(std::uint8_t addr) const {
        const auto it = pages.find(addr);
        return (it != pages.end()) ? it->second : 0u;
    }

    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *) override { return R8BusProbeStatus::Hit; }
    int readByte(std::uint8_t, std::uint8_t, std::uint8_t &out, R8BusStatus *) override {
        ++readCount;
        out = 0u;
        return 0;
    }
    int writeByte(std::uint8_t address, std::uint8_t command,
                  std::uint8_t value, R8BusStatus *) override {
        byteWrites.push_back(ByteWrite{address, command, value});
        if (command == 0x00u) pages[address] = value;
        return 0;
    }
    int readWord(std::uint8_t address, std::uint8_t command, std::uint16_t &out, R8BusStatus *) override {
        ++readCount;
        const auto it = words.find(wordKey(address, curPage(address), command));
        if (it != words.end()) {
            out = it->second;
            return 0;
        }
        const auto it0 = words.find(wordKey(address, 0u, command));
        out = (it0 != words.end()) ? it0->second : 0u;
        return 0;
    }
    int writeWord(std::uint8_t address, std::uint8_t command, std::uint16_t value, R8BusStatus *) override {
        const std::uint8_t pg = curPage(address);
        wordWrites.push_back(WordWrite{address, pg, command, value});
        words[wordKey(address, pg, command)] = value;
        return 0;
    }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                  std::uint8_t *, std::size_t, R8BusStatus *) override { return 0; }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t,
                   const std::uint8_t *, std::size_t, R8BusStatus *) override { return 0; }
    int resetController() override { return 0; }

    unsigned readCount = 0u;
    std::map<std::uint8_t, std::uint8_t> pages;
    std::map<std::uint32_t, std::uint16_t> words;
    std::vector<ByteWrite> byteWrites;
    std::vector<WordWrite> wordWrites;
};

class GuiMockMemCfg final : public PlatformMemCfgSeam {
public:
    int setUfsMinMaxRatio(unsigned ccd, std::uint8_t minR, std::uint8_t maxR) override {
        ufsCalls.push_back(std::make_pair(ccd, std::make_pair(minR, maxR)));
        return 0;
    }
    int setOcTurboRatioLimits(bool isECore, unsigned ccd,
                              const std::vector<std::uint8_t> &ratios) override {
        const std::uint8_t r0 = ratios.empty() ? static_cast<std::uint8_t>(0u) : ratios[0];
        trlCalls.push_back(std::make_pair(isECore ? 1u : 0u, std::make_pair(ccd, r0)));
        return 0;
    }
    int maxOutAllLimits() override { ++maxOutCalls; return 0; }
    int readPm1Telemetry(std::vector<double> &valuesOut) override {
        valuesOut = pm1Values;
        return 0;
    }
    int readNvlAdcRailMv(unsigned railIndex, double &mvOut) override {
        mvOut = (railIndex == 0u) ? 1125.0 : 1140.0;
        return 0;
    }
    int readNvlAdcVftMv(std::vector<double> &perCoreMvOut) override {
        perCoreMvOut = adcVftMv;
        return 0;
    }
    int printGnrReportSections(
        std::vector<std::pair<std::string, std::string> > &sectionsOut) override {
        sectionsOut.clear();
        const auto &names = IntelReportUiTool::gnrSpReportSectionNames();
        for (std::size_t i = 0; i < names.size(); ++i) {
            sectionsOut.push_back(std::make_pair(std::string(names[i]), std::string("ok")));
        }
        return 0;
    }

    std::vector<std::pair<unsigned, std::pair<std::uint8_t, std::uint8_t> > > ufsCalls;
    std::vector<std::pair<unsigned, std::pair<unsigned, std::uint8_t> > > trlCalls;
    unsigned maxOutCalls = 0u;
    std::vector<double> pm1Values = {100.0, 200.0, 300.0};
    std::vector<double> adcVftMv = {1211.0, 1188.0};
};

class GuiMockR8Igcl final : public R8IgclBackend {
public:
    unsigned initCalls = 0u;
    unsigned closeCalls = 0u;
    int init(std::uint32_t &ctlResult) override {
        ++initCalls;
        ctlResult = 0u;
        return 0;
    }
    int enumerateAdapters(std::vector<R8ArcAdapterInfo> &out) override {
        out.clear();
        out.push_back(R8ArcAdapterInfo(0u, 1u, "Intel Arc Mock DRM"));
        return 0;
    }
    int setOverclockWaiver(std::uint32_t) override { return 0; }
    int readTelemetrySample(std::uint32_t, R8ArcTelemetrySnapshot &out) override {
        out = R8ArcTelemetrySnapshot();
        out.power.valid = true;
        out.power.gpuFreqMhz = 2400.0;
        out.power.gpuVoltageV = 1.05;
        out.power.gpuTempC = 64.0;
        out.powerDomains.push_back(R8ArcPowerDomain("PwrHandle0", true, 50000.0, 210000.0));
        return 0;
    }
    void close() override { ++closeCalls; }
};

class GuiMockWritableIgcl final : public IgclAdapter {
public:
    std::uint32_t init() override { return kCtlResultSuccess; }
    std::uint32_t enumerateAndWaive(std::uint32_t &adapterCount) override {
        adapterCount = 1u;
        return kCtlResultSuccess;
    }
    std::uint32_t getProperties(IgclOcProps &out) override {
        out.supported = true;
        out.powerMin = 50.0;
        out.powerMax = 300.0;
        return kCtlResultSuccess;
    }
    std::uint32_t getState(IgclOcState &out) override {
        out = state;
        return kCtlResultSuccess;
    }
    std::uint32_t applyState(const IgclOcState &in, bool useLock) override {
        state = in;
        lastUseLock = useLock;
        ++applyCalls;
        return kCtlResultSuccess;
    }
    void close() override { ++closeCalls; }

    IgclOcState state;
    bool lastUseLock = false;
    unsigned applyCalls = 0u;
    unsigned closeCalls = 0u;
};

class GuiMockPlatformEnv final : public PlatformEnv {
public:
    std::string motherboardName() const override { return mobo; }
    std::string cpuBrandString() const override { return brand; }
    bool isProcessRunning(const std::string &) const override { return false; }
    bool findWindowByName(const std::string &name) const override {
        queriedWindows.push_back(name);
        return windowFound;
    }
    int sendHotkeyF7() override { return -ENOTSUP; }

    std::string mobo = "ROG MAXIMUS VZEDC HERO";
    std::string brand = "Intel Test CPU";
    bool windowFound = true;
    mutable std::vector<std::string> queriedWindows;
};

R9PanelLiveContext makeMockContext(const std::shared_ptr<GuiMockBus> &bus,
                                   const std::shared_ptr<GuiMockSmbus> &ecSmb = std::shared_ptr<GuiMockSmbus>(),
                                   const std::shared_ptr<R8IgclBackend> &igcl = std::shared_ptr<R8IgclBackend>()) {
    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.initialCpu = 0u;
    if (bus) {
        ctx.transports = makeR9LiveTransportBundleFromBus(bus);
    }
    if (ecSmb) {
        ctx.transports.ecSmbus = ecSmb;
    }
    if (igcl) {
        ctx.transports.igcl = igcl;
    }
    return ctx;
}

std::vector<CoreDescriptor> makeHybridCores() {
    std::vector<CoreDescriptor> cores(4);
    cores[0].cpuIndex = 0u; cores[0].physId = 1u; cores[0].isPCore = true;  cores[0].fusedRatio = 55u; cores[0].fusedVidMv = 1000.0; cores[0].useLiveBclk = true;
    cores[1].cpuIndex = 1u; cores[1].physId = 2u; cores[1].isPCore = true;  cores[1].fusedRatio = 50u; cores[1].fusedVidMv = 1050.0; cores[1].useLiveBclk = false;
    cores[2].cpuIndex = 2u; cores[2].physId = 3u; cores[2].isPCore = false; cores[2].fusedRatio = 45u; cores[2].fusedVidMv = 1100.0; cores[2].useLiveBclk = false;
    cores[3].cpuIndex = 3u; cores[3].physId = 4u; cores[3].isPCore = false; cores[3].fusedRatio = 44u; cores[3].fusedVidMv = 1200.0; cores[3].useLiveBclk = false;
    return cores;
}

} // namespace

class R9D08GuiTest : public QObject {
    Q_OBJECT

private slots:
    void parityCatalogAndZeroIoConstructor();
    void detachedContextFailsSafely();
    void writeConfirmationCancelBlocksAllHardwareWrites();
    void adlXocLivePatchAndProfileRoundTrip();
    void arlXocQ04FixAndEcSmbus1p8();
    void gnrXocCurvePlotAndR23Apply();
    void nvlXocAllR8DiffsAndProfileRoundTrip();
    void pm0Pm2Pm3TelemetryAndBounds();
    void perfBiasAllThreeTools();
    void arcOcQ01SafeAndIgclBridgeAndWritable();
    void hgsAndPerfMetricsQ09();
    void hedtSkewFreqValidReportAndLaunchAudit();
    void offlineCaptureDecodeAndTableExports();
    void liveVrmBridgeAdapterVidEncodingAndArb();
    void liveFallbackMemCfgSeamTrlAndAdcParity();
    void dialogSuppressionEnvVarAndSetLiveContext();
    void amdHostIntelOnlyGuardsAndArcExempt();
    void r16Pm0LiveRaplAndIntelGenGuards();
};

void R9D08GuiTest::parityCatalogAndZeroIoConstructor() {
    const R9ParityEntry *entry = findR9ParityByFeatureId("r9.d08.xoc_pm_tools");
    QVERIFY(entry != nullptr);
    QCOMPARE(QString::fromStdString(entry->domain), QStringLiteral("D08"));
    QCOMPARE(QString::fromStdString(entry->guiObjectName), QStringLiteral("r9D08XocPmToolsPanel"));
    QCOMPARE(QString::fromStdString(entry->cliCommand), QStringLiteral("r9-intel-xoc-pm"));
    QCOMPARE(static_cast<int>(entry->cliSubcommands.size()), 12);

    auto bus = std::make_shared<GuiMockBus>();
    auto igcl = std::make_shared<GuiMockR8Igcl>();
    R9PanelLiveContext ctx = makeMockContext(bus, std::shared_ptr<GuiMockSmbus>(), igcl);

    R9D08XocPmToolsPanel panel(ctx);
    QCOMPARE(panel.objectName(), QStringLiteral("r9D08XocPmToolsPanel"));
    QCOMPARE(panel.subcommandTabs()->count(), 12);
    QVERIFY(!panel.isPollingActive());
    QVERIFY(!panel.pm0Timer()->isActive());
    QVERIFY(!panel.pm2Timer()->isActive());
    QVERIFY(!panel.pm3Timer()->isActive());
    QVERIFY(!panel.perfMetricTimer()->isActive());

    // ZERO hardware / IGCL I/O during construction!
    QCOMPARE(bus->totalOps, 0u);
    QCOMPARE(igcl->initCalls, 0u);
}

void R9D08GuiTest::detachedContextFailsSafely() {
    R9PanelLiveContext emptyCtx;
    emptyCtx.suppressDialogs = true;
    R9D08XocPmToolsPanel panel(emptyCtx);
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    panel.onAdlApplyVoltages();
    QCOMPARE(panel.lastError(), -ENODEV);
    panel.onPm0SampleTick();
    QCOMPARE(panel.lastError(), -ENODEV);
    panel.onPm0TogglePoll(true);
    QVERIFY(!panel.pm0Timer()->isActive());
    panel.onHgsProbeSupport();
    QCOMPARE(panel.lastError(), -ENODEV);
    panel.onPerfMetricsSample();
    QCOMPARE(panel.lastError(), -ENODEV);
}

void R9D08GuiTest::writeConfirmationCancelBlocksAllHardwareWrites() {
    auto bus = std::make_shared<GuiMockBus>();
    auto vrm = std::make_shared<GuiMockVrm>();
    auto smbus = std::make_shared<GuiMockSmbus>();
    auto memCfg = std::make_shared<GuiMockMemCfg>();
    auto writableIgcl = std::make_shared<GuiMockWritableIgcl>();

    R9PanelLiveContext ctx = makeMockContext(bus, smbus);
    R9D08XocPmToolsPanel panel(ctx);
    panel.setCoreDescriptors(makeHybridCores());
    panel.setVrmOverrides(vrm, vrm);
    panel.setMemCfgSeamOverride(memCfg);
    panel.setIgclAdapterOverride(writableIgcl);

    // First verify read-only Arc init does NOT invoke confirm hook
    int confirmCalls = 0;
    panel.setConfirmHook([&confirmCalls](const QString &, const QString &) {
        ++confirmCalls;
        return false; // Reject EVERY hardware write!
    });

    panel.onArcOcInit();
    QCOMPARE(confirmCalls, 0);
    QVERIFY(panel.arcOcTool().initialized());

    // Prepare non-empty ARL/NVL fields so validation passes and reaches confirmation gate
    panel.findChild<QLineEdit *>("arlVcoreEdit")->setText(QStringLiteral("1300"));
    panel.findChild<QLineEdit *>("nvlVcoreEdit")->setText(QStringLiteral("1350"));

    bus->clearCounters();
    vrm->writeHistory.clear();
    smbus->byteWrites.clear();
    writableIgcl->applyCalls = 0u;

    panel.onAdlStepPPlus();
    panel.onAdlApplyVoltages();
    panel.onArlInit();
    panel.onArlApplyVoltages();
    panel.onGnrInit();
    panel.onGnrApplyManualVoltages();
    panel.onGnrApplyR23Config();
    panel.onNvlInit();
    panel.onNvlApplyVoltages();
    panel.onPerfBiasApplyIntel();
    panel.onPerfBiasApplyArl();
    panel.onPerfBiasApplyGnr();
    panel.onArcOcApply();
    panel.onHgsWriteRow();
    panel.onPerfMetricsEnable();
    panel.onPerfMetricsDisable();
    panel.onHedtApplyVoltageSkew();
    panel.onHedtApplyRatioSkew();
    panel.onFreqValidInit();
    panel.onFreqValidApply();
    panel.onFreqValidCloseRestore();

    QCOMPARE(confirmCalls, 21);
    QCOMPARE(bus->msrWrites, 0u);
    QCOMPARE(vrm->writeHistory.size(), static_cast<std::size_t>(0u));
    QCOMPARE(smbus->byteWrites.size(), static_cast<std::size_t>(0u));
    QCOMPARE(writableIgcl->applyCalls, 0u);
    QVERIFY(panel.statusText().contains(QStringLiteral("Cancelled")));
}

void R9D08GuiTest::adlXocLivePatchAndProfileRoundTrip() {
    auto bus = std::make_shared<GuiMockBus>();
    auto vrm6926 = std::make_shared<GuiMockVrm>();
    auto vrm2940 = std::make_shared<GuiMockVrm>();
    vrm6926->regs[kVrmRegVcoreMv] = 1650u;

    R9D08XocPmToolsPanel panel(makeMockContext(bus));
    panel.setVrmOverrides(vrm6926, vrm2940);
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    // Enable XOC! Risky! at Core0 Temp == 0 -> P +1 must trigger 2050mV LN2 patch + restore!
    panel.findChild<QCheckBox *>("adlRiskyCheck")->setChecked(true);
    panel.findChild<QSpinBox *>("adlCore0TempSpin")->setValue(0);
    panel.findChild<QSpinBox *>("adlPRatioSpin")->setValue(55);
    panel.findChild<QPushButton *>("adlPPlusBtn")->click();

    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(panel.adlController().state().pRatio, 56);
    QCOMPARE(vrm6926->writeHistory.size(), static_cast<std::size_t>(2u));
    QCOMPARE(vrm6926->writeHistory[0].second, static_cast<std::uint16_t>(2050u));
    QCOMPARE(vrm6926->writeHistory[1].second, static_cast<std::uint16_t>(1650u));
    QCOMPARE(bus->getMsr(0u, kMsrTurboRatioLimit), fillEightBytes(56u));

    // Apply all 4 voltage rails
    panel.findChild<QSpinBox *>("adlVcoreSpin")->setValue(1420);
    panel.findChild<QCheckBox *>("adlApplyVcoreCheck")->setChecked(true);
    panel.findChild<QSpinBox *>("adlVrm2940Spin")->setValue(1850);
    panel.findChild<QCheckBox *>("adlApplyVrm2940Check")->setChecked(true);
    panel.findChild<QSpinBox *>("adlIvrSaSpin")->setValue(1280);
    panel.findChild<QCheckBox *>("adlApplyIvrSaCheck")->setChecked(true);
    panel.findChild<QSpinBox *>("adlIvrL2Spin")->setValue(1190);
    panel.findChild<QCheckBox *>("adlApplyIvrL2Check")->setChecked(true);
    panel.findChild<QPushButton *>("adlApplyVoltagesBtn")->click();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(vrm6926->regs[kVrmRegVcoreMv], static_cast<std::uint16_t>(1420u));
    QCOMPARE(vrm2940->regs[kVrmRegAuxMv], static_cast<std::uint16_t>(1850u));

    // 7-line .sav round-trip
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString savPath = tmpDir.filePath(QStringLiteral("adl.sav"));
    QVERIFY(panel.saveAdlProfileFile(savPath));
    panel.findChild<QSpinBox *>("adlVcoreSpin")->setValue(1000);
    QVERIFY(panel.loadAdlProfileFile(savPath, false));
    QCOMPARE(panel.findChild<QSpinBox *>("adlVcoreSpin")->value(), 1420);
    QCOMPARE(panel.findChild<QSpinBox *>("adlPRatioSpin")->value(), 56);
}

void R9D08GuiTest::arlXocQ04FixAndEcSmbus1p8() {
    auto bus = std::make_shared<GuiMockBus>();
    auto vrm = std::make_shared<GuiMockVrm>();
    auto smbus = std::make_shared<GuiMockSmbus>();
    vrm->regs[kVrmRegVcoreMv] = 1250u;
    bus->ocmbByCmd[0x80000026u] = TestOcmbReply(0u, 0u, 6u, false); // 16.67 MHz

    R9D08XocPmToolsPanel panel(makeMockContext(bus, smbus));
    panel.setCoreDescriptors(makeHybridCores());
    panel.setVrmOverrides(vrm);
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    for (unsigned dom = 0u; dom <= 7u; ++dom) {
        bus->ocmbByCmd[0x80000028u | (dom << 8)] = TestOcmbReply(0u, 0u, 0xaa000000u, false);
    }
    panel.findChild<QPushButton *>("arlInitBtn")->click();
    QCOMPARE(panel.lastError(), 0);
    QVERIFY(std::fabs(panel.arlController().granularStepMhz() - 16.67) < 0.01);
    unsigned arlVlim29 = 0u;
    for (std::size_t i = 0u; i < bus->ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(bus->ocmbWrites[i].value >> 32);
        const std::uint32_t eax = static_cast<std::uint32_t>(bus->ocmbWrites[i].value & 0xffffffffu);
        if ((cmd & 0xffu) == 0x29u) {
            QCOMPARE(eax, static_cast<std::uint32_t>(0xaa00067au));
            ++arlVlim29;
        }
    }
    QCOMPARE(arlVlim29, 8u);

    // Apply voltages: verify Q04 fix (E-cores 2,3 get 1160 mV; P-cores 0,1 get 1380 mV once!)
    bus->clearCounters();
    smbus->byteWrites.clear();
    panel.findChild<QLineEdit *>("arlVcoreEdit")->setText(QStringLiteral("1320"));
    panel.findChild<QLineEdit *>("arlPCoreVEdit")->setText(QStringLiteral("1380"));
    panel.findChild<QLineEdit *>("arlECoreVEdit")->setText(QStringLiteral("1160"));
    panel.findChild<QLineEdit *>("arlV1p8Edit")->setText(QStringLiteral("1930"));
    panel.findChild<QLineEdit *>("arlRingVEdit")->setText(QStringLiteral("1210"));
    panel.findChild<QPushButton *>("arlApplyVoltagesBtn")->click();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(vrm->regs[kVrmRegVcoreMv], static_cast<std::uint16_t>(1320u));
    QCOMPARE(smbus->byteWrites.size(), static_cast<std::size_t>(1u));
    QCOMPARE(smbus->byteWrites[0].val, static_cast<std::uint8_t>(0x0du));

    std::map<unsigned, int> ocmbVoltByCpu;
    for (std::size_t i = 0; i < bus->ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(bus->ocmbWrites[i].value >> 32);
        if (cmd == 0x80000011u) {
            const std::uint32_t vid = static_cast<std::uint32_t>((bus->ocmbWrites[i].value >> 8) & 0xfffu);
            ocmbVoltByCpu[bus->ocmbWrites[i].cpu] = decodeOcmbVid(vid);
        }
    }
    QVERIFY(std::abs(ocmbVoltByCpu[0u] - 1380) <= 1);
    QVERIFY(std::abs(ocmbVoltByCpu[2u] - 1160) <= 1);
    QVERIFY(std::abs(ocmbVoltByCpu[3u] - 1160) <= 1);

    // 8-line .sav round-trip
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString savPath = tmpDir.filePath(QStringLiteral("arl.sav"));
    QVERIFY(panel.saveArlProfileFile(savPath));
    QVERIFY(panel.loadArlProfileFile(savPath));
    QCOMPARE(panel.findChild<QLineEdit *>("arlECoreVEdit")->text(), QStringLiteral("1160"));
}

void R9D08GuiTest::gnrXocCurvePlotAndR23Apply() {
    auto bus = std::make_shared<GuiMockBus>();
    auto vrm = std::make_shared<GuiMockVrm>();
    auto memCfg = std::make_shared<GuiMockMemCfg>();

    R9D08XocPmToolsPanel panel(makeMockContext(bus));
    panel.setCoreDescriptors(makeHybridCores());
    panel.setVrmOverrides(vrm);
    panel.setMemCfgSeamOverride(memCfg);
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    panel.findChild<QSpinBox *>("gnrMinFreqSpin")->setValue(5200);
    panel.findChild<QSpinBox *>("gnrMaxFreqSpin")->setValue(6000);
    panel.findChild<QSpinBox *>("gnrMaxVoltSpin")->setValue(1350);

    // Read-only curve preview plots onto R9SimpleCurveWidget (zero hardware writes!)
    bus->clearCounters();
    panel.findChild<QPushButton *>("gnrPreviewR23Btn")->click();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(bus->msrWrites, 0u);
    QVERIFY(panel.gnrCurveWidget()->seriesCount() == 1);
    QVERIFY(panel.tableForTab(R9D08XocPmToolsPanel::TabGnrXoc)->rowCount() >= 9);

    const QPixmap shot = panel.gnrCurveWidget()->grab();
    QVERIFY(!shot.isNull() && shot.width() > 0 && shot.height() > 0);
    QVERIFY(panel.gnrCurveWidget()->paintCount() >= 1u);

    // Apply -110C R23 Config emits xoc_set()
    panel.findChild<QPushButton *>("gnrApplyR23Btn")->click();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(panel.gnrController().xocSetEmitCount(), 1u);
    QVERIFY(panel.findChild<QLabel *>("gnrXocEmitLabel")->text().contains(QStringLiteral("1")));

    // Manual VCore clamped <= 3000 mV
    panel.findChild<QSpinBox *>("gnrVcoreSpin")->setValue(3450);
    panel.findChild<QPushButton *>("gnrApplyManualBtn")->click();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(vrm->regs[kVrmRegVcoreMv], static_cast<std::uint16_t>(3000u));

    // Ring step invokes UFS seam
    panel.findChild<QPushButton *>("gnrRingPlusBtn")->click();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(memCfg->ufsCalls.size(), static_cast<std::size_t>(2u));
}

void R9D08GuiTest::nvlXocAllR8DiffsAndProfileRoundTrip() {
    auto bus = std::make_shared<GuiMockBus>();
    auto vrm = std::make_shared<GuiMockVrm>();
    auto smbus = std::make_shared<GuiMockSmbus>();
    auto memCfg = std::make_shared<GuiMockMemCfg>();
    vrm->regs[kVrmRegVcoreMv] = 1380u;

    R9D08XocPmToolsPanel panel(makeMockContext(bus, smbus));
    std::vector<CoreDescriptor> cores(2);
    cores[0].cpuIndex = 0u; cores[0].physId = 3u; cores[0].isPCore = true;  cores[0].fusedRatio = 57u;
    cores[1].cpuIndex = 1u; cores[1].physId = 9u; cores[1].isPCore = false; cores[1].fusedRatio = 46u;
    panel.setCoreDescriptors(cores);
    panel.setVrmOverrides(vrm);
    panel.setMemCfgSeamOverride(memCfg);
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    // Select checkVrm 0x16 -> VRM_PARENT 0x0b56 (verify D08-BUG-1 0x80000014/15 bit 3 & D08-BUG-2 0x80000028/29)
    bus->ocmbByCmd[0x80000014u] = TestOcmbReply(0u, 0u, 0x00000001u, false);
    for (unsigned dom = 0u; dom <= 8u; ++dom) {
        bus->ocmbByCmd[0x80000028u | (dom << 8)] = TestOcmbReply(0u, 0u, 0xaa000000u, false);
    }
    panel.findChild<QComboBox *>("nvlCheckVrmCombo")->setCurrentIndex(1);
    panel.findChild<QPushButton *>("nvlInitBtn")->click();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(panel.nvlController().selectedVrmId(), static_cast<std::uint16_t>(0x0b56u));
    QCOMPARE(memCfg->maxOutCalls, 1u);
    bool sawNvlOverride15 = false;
    unsigned nvlVlim29 = 0u;
    for (std::size_t i = 0u; i < bus->ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(bus->ocmbWrites[i].value >> 32);
        const std::uint32_t eax = static_cast<std::uint32_t>(bus->ocmbWrites[i].value & 0xffffffffu);
        if (cmd == 0x80000015u && eax == 0x00000009u) sawNvlOverride15 = true;
        if ((cmd & 0xffu) == 0x29u) {
            QCOMPARE(eax, static_cast<std::uint32_t>(0xaa00067au));
            ++nvlVlim29;
        }
    }
    QVERIFY(sawNvlOverride15);
    QCOMPARE(nvlVlim29, 9u);

    // Step ring updates label_14
    panel.findChild<QSpinBox *>("nvlRingRatioSpin")->setValue(40);
    panel.findChild<QPushButton *>("nvlRingPlusBtn")->click();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(QString::fromStdString(panel.nvlController().label14Text()), QStringLiteral("41"));
    QVERIFY(panel.findChild<QLabel *>("nvlLabel14Readout")->text().contains(QStringLiteral("41")));

    // VCore clamped <= 2400 mV + status 0x12 auto-stepdown retry
    bus->ocmbQueue.clear();
    bus->ocmbQueue.push_back(TestOcmbReply(0u, 0x00u, 0x00000000u, false)); // P0 GET
    bus->ocmbQueue.push_back(TestOcmbReply(0u, 0x12u, 0x00000000u, false)); // P0 SET #1 -> 0x12
    bus->ocmbQueue.push_back(TestOcmbReply(0u, 0x00u, 0x00000000u, false)); // P0 SET #2 -> OK
    panel.findChild<QLineEdit *>("nvlVcoreEdit")->setText(QStringLiteral("2800"));
    panel.findChild<QLineEdit *>("nvlPCoreVEdit")->setText(QStringLiteral("1350"));
    panel.findChild<QLineEdit *>("nvlECoreVEdit")->clear();
    panel.findChild<QLineEdit *>("nvlV1p8Edit")->clear();
    panel.findChild<QLineEdit *>("nvlRingVEdit")->clear();
    panel.findChild<QPushButton *>("nvlApplyVoltagesBtn")->click();

    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(vrm->regs[kVrmRegVcoreMv], static_cast<std::uint16_t>(2400u));
    QCOMPARE(panel.nvlController().lastStepdownRetries(), 1u);

    // Save & Load+Apply .sav round-trip
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString savPath = tmpDir.filePath(QStringLiteral("nvl.sav"));
    QVERIFY(panel.saveNvlProfileFile(savPath));
    QVERIFY(panel.loadNvlProfileFile(savPath));
    QCOMPARE(panel.nvlController().state().vcoreMv, 2400);
}

void R9D08GuiTest::pm0Pm2Pm3TelemetryAndBounds() {
    auto bus = std::make_shared<GuiMockBus>();
    auto memCfg = std::make_shared<GuiMockMemCfg>();
    auto env = std::make_shared<GuiMockPlatformEnv>();

    bus->setMsr(0u, kMsrUcodeRev, 0x00000129ULL << 32);
    bus->setMsr(0u, kMsrPkgEnergyStatus, 1000ULL);
    bus->setMsr(0u, kMsrPerfStatus, (10240ULL << 32) | (52ULL << 8));
    bus->setMsr(0u, kMsrThermStatus, 35ULL << 16);
    bus->setMsr(1u, kMsrPerfStatus, (8192ULL << 32) | (48ULL << 8));
    bus->setMsr(1u, kMsrThermStatus, 40ULL << 16);

    std::vector<CoreDescriptor> cores(2);
    cores[0].cpuIndex = 0u; cores[0].physId = 1u; cores[0].fusedRatio = 55u; cores[0].useLiveBclk = true;
    cores[1].cpuIndex = 1u; cores[1].physId = 2u; cores[1].fusedRatio = 50u; cores[1].useLiveBclk = false;

    R9D08XocPmToolsPanel panel(makeMockContext(bus));
    panel.setCoreDescriptors(cores);
    panel.setMemCfgSeamOverride(memCfg);
    panel.setPlatformEnvOverride(env);

    // PM0
    panel.onPm0Init();
    QCOMPARE(panel.lastError(), 0);
    bus->setMsr(0u, kMsrPkgEnergyStatus, 2600ULL);
    panel.findChild<QDoubleSpinBox *>("pm0BclkSpin")->setValue(0.0); // -> 100.0 fallback
    panel.onPm0SampleTick();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(panel.tableForTab(R9D08XocPmToolsPanel::TabPm0)->rowCount(), 2);
    QCOMPARE(panel.tableForTab(R9D08XocPmToolsPanel::TabPm0)->item(0, 2)->text(), QStringLiteral("5200"));

    // PM2 normal + Q11 bounded 200-poll stall protection
    panel.onPm2SampleTick();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(panel.pm2Monitor().restretchCount(), 1u);

    bus->clearCounters();
    bus->ocmbByCmd[0x8000001cu] = TestOcmbReply(0u, 0u, 0u, true); // hang forever
    panel.onPm2SampleTick();
    QCOMPARE(panel.lastError(), -ETIMEDOUT);
    QCOMPARE(bus->ocmbReads, 200u);
    bus->ocmbByCmd.erase(0x8000001cu);

    // PM3: core 0 uses MSR 0x196 fast path, core 1 falls back to MSR 0x198, VZEDC ADC enabled
    bus->setMsr(0u, kMsrCorePllRatioVolt, (500ULL << 16) | 330ULL);
    bus->setMsr(1u, kMsrCorePllRatioVolt, 0ULL);
    panel.findChild<QCheckBox *>("pm3UseAdcCheck")->setChecked(true);
    panel.onPm3Init();
    QCOMPARE(panel.lastError(), 0);
    QVERIFY(panel.pm3Monitor().usesMsr196FastPath());
    QVERIFY(panel.pm3Monitor().usingAdcReader());

    // Tick 0 polls OCMB 0x1c; tick 1 skips OCMB 0x1c
    panel.onPm3SampleTick();
    QCOMPARE(panel.lastError(), 0);
    QTableWidget *pm3Tbl = panel.tableForTab(R9D08XocPmToolsPanel::TabPm3);
    QCOMPARE(pm3Tbl->rowCount(), 2);
    QCOMPARE(pm3Tbl->item(0, 1)->text(), QStringLiteral("MSR 0x196"));
    QCOMPARE(pm3Tbl->item(1, 1)->text(), QStringLiteral("MSR 0x198"));
    QCOMPARE(pm3Tbl->item(0, 4)->text(), QStringLiteral("1211")); // ADC override

    bus->clearCounters();
    panel.onPm3SampleTick();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(pm3Tbl->item(0, 6)->text(), QStringLiteral("(skip)"));

    // Poll toggle starts and clean close stops timer
    panel.onPm0TogglePoll(true);
    QVERIFY(panel.pm0Timer()->isActive());
    panel.close();
    QVERIFY(!panel.isPollingActive());
}

void R9D08GuiTest::perfBiasAllThreeTools() {
    auto bus = std::make_shared<GuiMockBus>();
    bus->setMsr(0u, kMsrSpecCtrl, 0x05ULL);

    R9D08XocPmToolsPanel panel(makeMockContext(bus));
    panel.setCoreDescriptors(makeHybridCores());
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    // Intel GB Bias
    panel.onPerfBiasReadIntel();
    QCOMPARE(panel.lastError(), 0);
    QVERIFY(!panel.findChild<QCheckBox *>("pbIntelEnableCheck")->isChecked());

    panel.findChild<QCheckBox *>("pbIntelEnableCheck")->setChecked(true);
    panel.onPerfBiasApplyIntel();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(bus->getMsr(0u, kMsrSpecCtrl), static_cast<std::uint64_t>(0x07ULL));

    // ARL Perf Bias preset 1 (R23 CB bias)
    panel.findChild<QComboBox *>("pbArlPresetCombo")->setCurrentIndex(1);
    panel.onPerfBiasApplyArl();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(bus->getMsr(0u, kMsrPrefetchCtrl), static_cast<std::uint64_t>(0x100ULL));

    // GNR-SP Perf Bias preview + apply (GB bias)
    panel.findChild<QComboBox *>("pbGnrPresetCombo")->setCurrentIndex(0);
    panel.onPerfBiasPreviewGnr();
    QCOMPARE(panel.lastError(), 0);
    QVERIFY(panel.tableForTab(R9D08XocPmToolsPanel::TabPerfBias)->rowCount() >= 4);

    panel.onPerfBiasApplyGnr();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(bus->getMsr(0u, kMsrGnrBias0x1a9), static_cast<std::uint64_t>(0x84848483ULL));
    QCOMPARE(bus->getMsr(0u, kMsrInvalidateLlc), static_cast<std::uint64_t>(0xffffffffffffffffULL));
}

void R9D08GuiTest::arcOcQ01SafeAndIgclBridgeAndWritable() {
    // 1. Default Linux stub (0x40000026) -> safe -ENODEV, NO process exit!
    R9PanelLiveContext emptyCtx;
    emptyCtx.suppressDialogs = true;
    R9D08XocPmToolsPanel stubPanel(emptyCtx);
    stubPanel.onArcOcInit();
    QCOMPARE(stubPanel.lastError(), -ENODEV);
    QCOMPARE(stubPanel.arcOcTool().lastIgclResult(), kCtlResultErrorLoad);
    QVERIFY(!stubPanel.arcOcTool().initialized());

    // 2. Live ctx.transports.igcl (R8IgclBackend) bridge -> init + refresh live telemetry
    //    AND honest read-only OC properties (`supported == false`, write fails safely with -EIO).
    auto r8Igcl = std::make_shared<GuiMockR8Igcl>();
    R9PanelLiveContext liveCtx = makeMockContext(std::shared_ptr<GuiMockBus>(), std::shared_ptr<GuiMockSmbus>(), r8Igcl);
    R9D08XocPmToolsPanel bridgePanel(liveCtx);
    bridgePanel.setConfirmHook([](const QString &, const QString &) { return true; });
    bridgePanel.onArcOcInit();
    QCOMPARE(bridgePanel.lastError(), 0);
    QVERIFY(bridgePanel.arcOcTool().initialized());
    QVERIFY(!bridgePanel.arcOcTool().properties().supported);
    bridgePanel.onArcOcRefresh();
    QCOMPARE(bridgePanel.lastError(), 0);
    QVERIFY(bridgePanel.findChild<QLabel *>("arcSummaryLabel")->text().contains(QStringLiteral("210.0W")));
    bridgePanel.onArcOcApply();
    QCOMPARE(bridgePanel.lastError(), -EIO);
    QCOMPARE(bridgePanel.arcOcTool().lastIgclResult(), kCtlResultGenericUnknown);
    bridgePanel.close();
    QVERIFY(r8Igcl->closeCalls >= 1u);

    // 3. Full writable IgclAdapter override -> Apply with *1000.0 mV/mW scaling
    auto writable = std::make_shared<GuiMockWritableIgcl>();
    R9D08XocPmToolsPanel wPanel(emptyCtx);
    wPanel.setIgclAdapterOverride(writable);
    wPanel.setConfirmHook([](const QString &, const QString &) { return true; });
    wPanel.onArcOcInit();
    QCOMPARE(wPanel.lastError(), 0);

    wPanel.findChild<QDoubleSpinBox *>("arcFreqOffsetSpin")->setValue(150.0);
    wPanel.findChild<QDoubleSpinBox *>("arcLockVoltSpin")->setValue(1.075);
    wPanel.findChild<QDoubleSpinBox *>("arcPowerLimitSpin")->setValue(225.5);
    wPanel.findChild<QCheckBox *>("arcUseLockCheck")->setChecked(true);
    wPanel.onArcOcApply();
    QCOMPARE(wPanel.lastError(), 0);
    QCOMPARE(writable->applyCalls, 1u);
    QVERIFY(writable->lastUseLock);
    QVERIFY(std::fabs(writable->state.lockVoltMvScaled - 1075.0) < 0.1);
    QVERIFY(std::fabs(writable->state.powerLimitMwScaled - 225500.0) < 0.1);
    wPanel.onArcOcClose();
    QCOMPARE(writable->closeCalls, 1u);
}

void R9D08GuiTest::hgsAndPerfMetricsQ09() {
    auto bus = std::make_shared<GuiMockBus>();
    bus->ocmbByCmd[0x80000026u] = TestOcmbReply(0u, 0u, 0u, false);
    bus->ocmbByCmd[0x80000026u | (4u << 8) | (2u << 16)] = TestOcmbReply(0u, 0u, 0x00000503u, false);
    bus->setMsr(0u, kMsrPerfCapabilities, 1ULL << 15);
    const std::uint64_t m329 = 255ULL | (51ULL << 8) | (102ULL << 56);
    bus->setMsr(0u, kMsrPerfMetrics, m329);
    bus->setMsr(1u, kMsrPerfMetrics, m329);

    R9D08XocPmToolsPanel panel(makeMockContext(bus));
    std::vector<CoreDescriptor> twoCores(2);
    twoCores[0].cpuIndex = 0u;
    twoCores[1].cpuIndex = 1u;
    panel.setCoreDescriptors(twoCores);
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    // HGS probe, read single row, read all 12 rows, write row
    panel.onHgsProbeSupport();
    QCOMPARE(panel.lastError(), 0);
    QVERIFY(panel.findChild<QLabel *>("hgsSupportLabel")->text().contains(QStringLiteral("YES")));

    panel.findChild<QSpinBox *>("hgsRowSpin")->setValue(4);
    panel.findChild<QSpinBox *>("hgsClassSpin")->setValue(2);
    panel.onHgsReadRow();
    QCOMPARE(panel.lastError(), 0);
    QTableWidget *hgsTbl = panel.tableForTab(R9D08XocPmToolsPanel::TabHgs);
    QCOMPARE(hgsTbl->rowCount(), 1);
    QCOMPARE(hgsTbl->item(0, 2)->text(), QStringLiteral("3"));
    QCOMPARE(hgsTbl->item(0, 3)->text(), QStringLiteral("5"));

    panel.onHgsReadAllRows();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(hgsTbl->rowCount(), 12);

    panel.findChild<QSpinBox *>("hgsPerfValSpin")->setValue(7);
    panel.findChild<QSpinBox *>("hgsEeValSpin")->setValue(9);
    panel.findChild<QCheckBox *>("hgsPerfNoOvCheck")->setChecked(true);
    panel.onHgsWriteRow();
    QCOMPARE(panel.lastError(), 0);

    // PerfMetrics availability, enable, sample (Q09 fixed SDM headers), clearStats, disable
    panel.onPerfMetricsCheckAvail();
    QCOMPARE(panel.lastError(), 0);
    panel.onPerfMetricsEnable();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(bus->getMsr(0u, kMsrPerfGlobalCtrl),
             static_cast<std::uint64_t>((0x0001000fULL << 32) | 0x000000ffULL));

    panel.onPerfMetricsSample();
    QCOMPARE(panel.lastError(), 0);
    QTableWidget *pmTbl = panel.tableForTab(R9D08XocPmToolsPanel::TabPerfMetrics);
    QCOMPARE(pmTbl->horizontalHeaderItem(1)->text(), QStringLiteral("Retiring%"));
    QCOMPARE(pmTbl->horizontalHeaderItem(8)->text(), QStringLiteral("Memory_Bound%"));
    QCOMPARE(pmTbl->rowCount(), 5); // 2 threads + Overall + Min + Max
    QCOMPARE(pmTbl->item(2, 1)->text(), QStringLiteral("100.00"));
    QCOMPARE(panel.perfMetricTool().sampleCount(), 1u);

    panel.onPerfMetricsClearStats();
    QCOMPARE(panel.perfMetricTool().sampleCount(), 0u);

    panel.onPerfMetricsDisable();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(bus->getMsr(0u, kMsrPerfGlobalCtrl), static_cast<std::uint64_t>(0ULL));
}

void R9D08GuiTest::hedtSkewFreqValidReportAndLaunchAudit() {
    auto bus = std::make_shared<GuiMockBus>();
    auto memCfg = std::make_shared<GuiMockMemCfg>();
    auto env = std::make_shared<GuiMockPlatformEnv>();
    bus->setMsr(0u, kMsrTurboRatioLimit, fillEightBytes(52u));
    bus->setMsr(0u, kMsrTurboRatioLimit1, fillEightBytes(50u));
    bus->setMsr(0u, kMsrAtomTurboLimit, fillEightBytes(41u));
    bus->setMsr(0u, kMsrClockModulation, 0x000000ffULL);

    R9D08XocPmToolsPanel panel(makeMockContext(bus));
    panel.setCoreDescriptors(makeHybridCores());
    panel.setMemCfgSeamOverride(memCfg);
    panel.setPlatformEnvOverride(env);
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    // HEDT Voltage Skew + Ratio Skew (Q15 fixed + D08-BUG-1 0x80000014/15 bit 3) + Hotkey Loop (-ENOTSUP)
    panel.onHedtApplyVoltageSkew();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(panel.tableForTab(R9D08XocPmToolsPanel::TabHedtTools)->rowCount(), 4);

    bus->clearCounters();
    bus->ocmbByCmd[0x80000014u] = TestOcmbReply(0u, 0u, 0x00000001u, false);
    panel.onHedtApplyRatioSkew();
    QCOMPARE(panel.lastError(), 0);
    QTableWidget *hedtTbl = panel.tableForTab(R9D08XocPmToolsPanel::TabHedtTools);
    QCOMPARE(hedtTbl->item(0, 2)->text(), QStringLiteral("55"));
    QCOMPARE(hedtTbl->item(3, 3)->text(), QStringLiteral("54")); // Q15 fixed!
    bool sawHedtOverride15 = false;
    for (std::size_t i = 0u; i < bus->ocmbWrites.size(); ++i) {
        const std::uint32_t cmd = static_cast<std::uint32_t>(bus->ocmbWrites[i].value >> 32);
        const std::uint32_t eax = static_cast<std::uint32_t>(bus->ocmbWrites[i].value & 0xffffffffu);
        if (cmd == 0x80000015u && eax == 0x00000009u) sawHedtOverride15 = true;
    }
    QVERIFY(sawHedtOverride15);
    QCOMPARE(encodeOcmbVid(1200), static_cast<std::uint32_t>(1228u));
    QCOMPARE(encodeOcmbVid(1620), static_cast<std::uint32_t>(1658u));

    panel.onHedtTestHotkeyLoop();
    QCOMPARE(panel.lastError(), -ENOTSUP);

    // FreqValid Init -> Apply (Q02 safe seam) -> Close & Restore (MSR 0x19a &= ~0x13)
    panel.onFreqValidInit();
    QCOMPARE(panel.lastError(), 0);
    panel.onFreqValidApply();
    QCOMPARE(panel.lastError(), 0);
    QVERIFY(panel.freqValidTool().lastWindowFound());
    panel.onFreqValidCloseRestore();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(bus->getMsr(0u, kMsrClockModulation), static_cast<std::uint64_t>(0x000000ecULL));

    // Intel Report (16 concerns + 15 GNR-SP sections) + Save
    panel.findChild<QCheckBox *>("repGnrSpCheck")->setChecked(true);
    panel.findChild<QSpinBox *>("repVrVoltLimitSpin")->setValue(1400);
    panel.findChild<QCheckBox *>("repPl1MaxedCheck")->setChecked(false);
    panel.findChild<QCheckBox *>("repVrTdcEnCheck")->setChecked(true);
    panel.onIntelReportGenerate();
    QCOMPARE(panel.lastError(), 0);
    QVERIFY(panel.findChild<QPlainTextEdit *>("repTextView")->toPlainText().contains(QStringLiteral("print_pcu")));

    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString repPath = tmpDir.filePath(QStringLiteral("report_out.txt"));
    QVERIFY(panel.saveIntelReportFile(repPath));
    QVERIFY(QFile::exists(repPath));

    // Launch Audit (8 actions)
    panel.findChild<QComboBox *>("launchPlatformCombo")->setCurrentIndex(3); // Intel NVL
    panel.onLaunchAuditRun();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(hedtTbl->rowCount(), 8);
    QCOMPARE(hedtTbl->item(0, 2)->text(), QStringLiteral("intel_pm3"));
}

void R9D08GuiTest::offlineCaptureDecodeAndTableExports() {
    R9PanelLiveContext emptyCtx;
    emptyCtx.suppressDialogs = true;
    R9D08XocPmToolsPanel panel(emptyCtx);

    // 1. Schema-1 envelope capture for nvl_xoc
    const QString nvlEnvelope = QStringLiteral(
        "{\"schema\":1,\"board\":\"nvl\",\"action\":\"nvl_xoc\","
        "\"inputs\":{\"checkvrm\":22,\"vcore_mv\":2800}}");
    QVERIFY(panel.loadOfflineCaptureJson(nvlEnvelope));
    QCOMPARE(panel.subcommandTabs()->currentIndex(), static_cast<int>(R9D08XocPmToolsPanel::TabNvlXoc));
    QTableWidget *nvlTbl = panel.activeTable();
    QVERIFY(nvlTbl != nullptr);
    QCOMPARE(nvlTbl->rowCount(), 2);
    QCOMPARE(nvlTbl->item(0, 2)->text(), QStringLiteral("0x0b56"));
    QCOMPARE(nvlTbl->item(1, 2)->text(), QStringLiteral("2400"));

    // 2. Flat capture with actionOverride for arc_oc (returns expected Q01 -ENODEV without exit(0))
    QVERIFY(panel.loadOfflineCaptureJson(QStringLiteral("{\"mode\":\"safe\"}"), QStringLiteral("arc_oc")));
    QCOMPARE(panel.lastError(), -ENODEV);
    QCOMPARE(panel.subcommandTabs()->currentIndex(), static_cast<int>(R9D08XocPmToolsPanel::TabArcOc));
    QCOMPARE(panel.activeTable()->item(1, 2)->text(), QStringLiteral("false"));

    // 3. Export CSV & JSON to files and verify content
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString csvPath = tmpDir.filePath(QStringLiteral("d08_out.csv"));
    const QString jsonPath = tmpDir.filePath(QStringLiteral("d08_out.json"));
    QVERIFY(panel.exportCurrentTableCsv(csvPath));
    QVERIFY(panel.exportCurrentTableJson(jsonPath));

    QFile csvFile(csvPath);
    QVERIFY(csvFile.open(QIODevice::ReadOnly));
    const QString csvText = QString::fromUtf8(csvFile.readAll());
    QVERIFY(csvText.contains(QStringLiteral("0x40000026")));

    QFile jsonFile(jsonPath);
    QVERIFY(jsonFile.open(QIODevice::ReadOnly));
    const QString jsonText = QString::fromUtf8(jsonFile.readAll());
    QVERIFY(jsonText.contains(QStringLiteral("igcl_init_rc")));

    // 4. Reject malformed JSON cleanly
    QVERIFY(!panel.loadOfflineCaptureJson(QStringLiteral("{invalid json")));
    QCOMPARE(panel.lastError(), -EINVAL);

    // 5. File-based capture load
    const QString capPath = tmpDir.filePath(QStringLiteral("adl_cap.json"));
    {
        QFile f(capPath);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("{\"board\":\"z790\",\"action\":\"adl_xoc\",\"inputs\":{\"xoc_risky\":true,\"core0_temp_c\":0,\"vcore_mv\":1600}}");
    }
    QVERIFY(panel.loadOfflineCaptureFile(capPath));
    QCOMPARE(panel.subcommandTabs()->currentIndex(), static_cast<int>(R9D08XocPmToolsPanel::TabAdlXoc));
    QCOMPARE(panel.activeTable()->item(1, 2)->text(), QStringLiteral("true"));
}

void R9D08GuiTest::liveVrmBridgeAdapterVidEncodingAndArb() {
    auto bus = std::make_shared<GuiMockBus>();
    auto ec = std::make_shared<GuiMockEc>();
    auto smbus = std::make_shared<GuiMockSmbus>();

    // Seed PMBus VRM3701 @ 0x40: ctrl 0xcf bit 11 active, VID 211 -> 245 + 5*211 = 1300 mV
    smbus->words[GuiMockSmbus::wordKey(0x40u, 0u, 0xcfu)] = 0x0800u;
    smbus->words[GuiMockSmbus::wordKey(0x40u, 0u, 0x21u)] = 211u;
    bus->ocmbByCmd[0x80000026u] = TestOcmbReply(0u, 0u, 6u, false);

    R9PanelLiveContext ctx = makeMockContext(bus, smbus);
    ctx.transports.ec = ec;
    // NOTE: NO setVrmOverrides(...)! Exercises real D08LiveVrmAdapter + R8VrmFactory!
    R9D08XocPmToolsPanel panel(ctx);
    panel.setCoreDescriptors(makeHybridCores());
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    // 1. ARL XOC (0x078a -> wrapped R8Vrm3701): init reads 1300 mV (NOT raw 211!)
    panel.onArlInit();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(panel.arlController().state().vcoreMv, 1300);
    QVERIFY(ec->stopCalls > 0u);
    QCOMPARE(ec->stopCalls, ec->startCalls);

    // 2. ARL XOC apply 1400 mV -> writes VID 231 ((1400-245)/5), NEVER raw 1400!
    smbus->wordWrites.clear();
    panel.findChild<QLineEdit *>("arlVcoreEdit")->setText(QStringLiteral("1400"));
    panel.findChild<QLineEdit *>("arlPCoreVEdit")->clear();
    panel.findChild<QLineEdit *>("arlECoreVEdit")->clear();
    panel.findChild<QLineEdit *>("arlV1p8Edit")->clear();
    panel.findChild<QLineEdit *>("arlRingVEdit")->clear();
    panel.onArlApplyVoltages();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(ec->stopCalls, ec->startCalls);
    bool sawArlVid231 = false;
    for (std::size_t i = 0; i < smbus->wordWrites.size(); ++i) {
        if (smbus->wordWrites[i].cmd == 0x21u) {
            QVERIFY(smbus->wordWrites[i].val != 1400u);
            if (smbus->wordWrites[i].val == 231u) sawArlVid231 = true;
        }
    }
    QVERIFY(sawArlVid231);

    // 3. NVL XOC Default (0x054c -> wrapped R8Vrm1356Svid): refresh reads 1400 mV,
    //    apply 2800 (clamped <= 2400 mV) writes VID 431 ((2400-245)/5), NEVER raw 2400!
    panel.onNvlRefreshVcore();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(panel.nvlController().state().vcoreMv, 1400);
    QCOMPARE(ec->stopCalls, ec->startCalls);

    smbus->wordWrites.clear();
    panel.findChild<QLineEdit *>("nvlVcoreEdit")->setText(QStringLiteral("2800"));
    panel.findChild<QLineEdit *>("nvlPCoreVEdit")->clear();
    panel.findChild<QLineEdit *>("nvlECoreVEdit")->clear();
    panel.findChild<QLineEdit *>("nvlV1p8Edit")->clear();
    panel.findChild<QLineEdit *>("nvlRingVEdit")->clear();
    panel.onNvlApplyVoltages();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(ec->stopCalls, ec->startCalls);
    bool sawNvlVid431 = false;
    for (std::size_t i = 0; i < smbus->wordWrites.size(); ++i) {
        if (smbus->wordWrites[i].cmd == 0x21u) {
            QVERIFY(smbus->wordWrites[i].val != 2400u);
            if (smbus->wordWrites[i].val == 431u) sawNvlVid431 = true;
        }
    }
    QVERIFY(sawNvlVid431);

    // 4. NVL XOC Alt (checkVrm 0x16 -> 0x0b56 -> wrapped R8Vrm2901: 490 + 10*code):
    //    apply 1350 mV writes VID 86 ((1350-490)/10), NEVER raw 1350!
    smbus->words[GuiMockSmbus::wordKey(0x40u, 0u, 0x21u)] = 81u; // 490 + 810 = 1300 mV
    panel.findChild<QComboBox *>("nvlCheckVrmCombo")->setCurrentIndex(1);
    panel.onNvlInit();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(panel.nvlController().selectedVrmId(), static_cast<std::uint16_t>(0x0b56u));
    QCOMPARE(panel.nvlController().state().vcoreMv, 1300);

    smbus->wordWrites.clear();
    panel.findChild<QLineEdit *>("nvlVcoreEdit")->setText(QStringLiteral("1350"));
    panel.onNvlApplyVoltages();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(ec->stopCalls, ec->startCalls);
    bool sawAltVid86 = false;
    for (std::size_t i = 0; i < smbus->wordWrites.size(); ++i) {
        if (smbus->wordWrites[i].cmd == 0x21u) {
            QVERIFY(smbus->wordWrites[i].val != 1350u);
            if (smbus->wordWrites[i].val == 86u) sawAltVid86 = true;
        }
    }
    QVERIFY(sawAltVid86);

    // 5. ADL XOC Aux VRM (resolveAuxVrm() -> wrapped R8Vrm2901 rail 2):
    //    apply vrm2940 = 1850 mV writes VID 136 ((1850-490)/10) to page 1, NEVER raw 1850!
    smbus->wordWrites.clear();
    panel.findChild<QCheckBox *>("adlApplyVcoreCheck")->setChecked(false);
    panel.findChild<QCheckBox *>("adlApplyVrm2940Check")->setChecked(true);
    panel.findChild<QSpinBox *>("adlVrm2940Spin")->setValue(1850);
    panel.findChild<QCheckBox *>("adlApplyIvrSaCheck")->setChecked(false);
    panel.findChild<QCheckBox *>("adlApplyIvrL2Check")->setChecked(false);
    panel.onAdlApplyVoltages();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(ec->stopCalls, ec->startCalls);
    bool sawAuxVid136 = false;
    for (std::size_t i = 0; i < smbus->wordWrites.size(); ++i) {
        if (smbus->wordWrites[i].cmd == 0x21u && smbus->wordWrites[i].page == 1u) {
            QVERIFY(smbus->wordWrites[i].val != 1850u);
            if (smbus->wordWrites[i].val == 136u) sawAuxVid136 = true;
        }
    }
    QVERIFY(sawAuxVid136);
}

void R9D08GuiTest::liveFallbackMemCfgSeamTrlAndAdcParity() {
    auto bus = std::make_shared<GuiMockBus>();
    auto env = std::make_shared<GuiMockPlatformEnv>();
    bus->setMsr(0u, kMsrCorePllRatioVolt, (500ULL << 16) | 330ULL); // 5501.1 MHz, 1250 mV
    bus->setMsr(1u, kMsrCorePllRatioVolt, (480ULL << 16) | 300ULL); // 5001.0 MHz, 1200 mV
    bus->setMsr(0u, kMsrThermStatus, 35ULL << 16);
    bus->setMsr(1u, kMsrThermStatus, 38ULL << 16);

    // NOTE: NO setMemCfgSeamOverride(...)! Exercises real LiveFallbackMemCfgSeam!
    R9D08XocPmToolsPanel panel(makeMockContext(bus));
    std::vector<CoreDescriptor> cores(2);
    cores[0].cpuIndex = 0u; cores[0].physId = 12u; cores[0].isPCore = true;  cores[0].ccd = 0u;
    cores[1].cpuIndex = 3u; cores[1].physId = 25u; cores[1].isPCore = false; cores[1].ccd = 1u;
    panel.setCoreDescriptors(cores);
    panel.setPlatformEnvOverride(env);
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    // 1. LiveFallbackMemCfgSeam::setOcTurboRatioLimits emits 8x OCMB 0x8000002b per CCD
    //    (commit bit 28 on slot 7, CCD bit 21) in addition to direct Wr1AD!
    bus->clearCounters();
    panel.findChild<QDoubleSpinBox *>("nvlPRatioSpin")->setValue(54.0);
    panel.onNvlStepPPlus();
    QCOMPARE(panel.lastError(), 0);
    unsigned direct1adWrites = 0u;
    unsigned ocmb2bCcd0 = 0u;
    unsigned ocmb2bCcd1 = 0u;
    bool sawCommit0 = false;
    bool sawCommit1 = false;
    for (std::size_t i = 0; i < bus->writes.size(); ++i) {
        if (bus->writes[i].reg == kMsrTurboRatioLimit) ++direct1adWrites;
        if (bus->writes[i].reg == kMsrOcMailbox) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(bus->writes[i].value >> 32);
            if ((cmd & 0xffu) == 0x2bu) {
                if ((cmd & (1u << 21)) == 0u) {
                    ++ocmb2bCcd0;
                    if ((cmd & (1u << 28)) != 0u) sawCommit0 = true;
                } else {
                    ++ocmb2bCcd1;
                    if ((cmd & (1u << 28)) != 0u) sawCommit1 = true;
                }
            }
        }
    }
    QCOMPARE(direct1adWrites, 1u);
    QCOMPARE(ocmb2bCcd0, 8u);
    QCOMPARE(ocmb2bCcd1, 8u);
    QVERIFY(sawCommit0 && sawCommit1);

    // 1b. LiveFallbackMemCfgSeam::setUfsMinMaxRatio targets per-CCD representative CPU & RMWs MSR 0x620
    //     preserving upper 48 bits, while stepRingRatio routes OCMB 0x80000210/211 with (physId << 13)!
    const std::uint64_t upper620a = 0x1111222233330000ULL;
    const std::uint64_t upper620b = 0xaaaa555566660000ULL;
    bus->setMsr(0u, kMsrUncoreRatioLimit, upper620a | 0x2828ULL);
    bus->setMsr(3u, kMsrUncoreRatioLimit, upper620b | 0x2828ULL);
    bus->clearCounters();
    panel.findChild<QSpinBox *>("nvlRingRatioSpin")->setValue(40);
    panel.onNvlStepRingPlus();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(bus->getMsr(0u, kMsrUncoreRatioLimit), upper620a | (41ULL << 8) | 41ULL);
    QCOMPARE(bus->getMsr(3u, kMsrUncoreRatioLimit), upper620b | (41ULL << 8) | 41ULL);
    bool sawRingPhys12 = false;
    bool sawRingPhys25 = false;
    for (std::size_t i = 0; i < bus->writes.size(); ++i) {
        if (bus->writes[i].reg == kMsrOcMailbox) {
            const std::uint32_t cmd = static_cast<std::uint32_t>(bus->writes[i].value >> 32);
            if (cmd == (0x80000211u | (12u << 13))) sawRingPhys12 = true;
            if (cmd == (0x80000211u | (25u << 13))) sawRingPhys25 = true;
        }
    }
    QVERIFY(sawRingPhys12 && sawRingPhys25);

    // 2. LiveFallbackMemCfgSeam::readNvlAdcRailMv / readNvlAdcVftMv works on live PM3 VZEDC ADC!
    bus->setMsr(3u, kMsrCorePllRatioVolt, (480ULL << 16) | 300ULL);
    bus->setMsr(3u, kMsrThermStatus, 38ULL << 16);
    panel.findChild<QCheckBox *>("pm3UseAdcCheck")->setChecked(true);
    panel.onPm3Init();
    QCOMPARE(panel.lastError(), 0);
    QVERIFY(panel.pm3Monitor().usingAdcReader());
    panel.onPm3SampleTick();
    QCOMPARE(panel.lastError(), 0);
    QTableWidget *pm3Tbl = panel.tableForTab(R9D08XocPmToolsPanel::TabPm3);
    QCOMPARE(pm3Tbl->rowCount(), 2);
    QCOMPARE(pm3Tbl->item(0, 4)->text(), QStringLiteral("1250"));
    QCOMPARE(pm3Tbl->item(1, 4)->text(), QStringLiteral("1200"));
}

void R9D08GuiTest::dialogSuppressionEnvVarAndSetLiveContext() {
    // W-03 & W-04: Verify OCTOOL_SUPPRESS_DIALOGS blocks all 8 QFileDialog sites AND
    // is re-checked by setLiveContext() even when ctx.suppressDialogs == false.
    qunsetenv("OCTOOL_SUPPRESS_DIALOGS");

    R9PanelLiveContext unsuppressedCtx;
    unsuppressedCtx.suppressDialogs = false;
    R9D08XocPmToolsPanel panel(unsuppressedCtx);

    qputenv("OCTOOL_SUPPRESS_DIALOGS", QByteArray("1"));
    // W-03: All 8 file-dialog entry points must return immediately without blocking on QFileDialog!
    panel.onLoadOfflineCaptureClicked();
    QCOMPARE(panel.lastError(), -EINVAL);
    panel.onAdlSaveProfile();
    panel.onAdlLoadProfile();
    panel.onArlSaveProfile();
    panel.onArlLoadProfile();
    panel.onNvlSaveProfile();
    panel.onNvlLoadProfile();
    panel.onIntelReportSave();

    // W-04: setLiveContext() re-checks OCTOOL_SUPPRESS_DIALOGS and latches suppressDialogs_ = true
    panel.setLiveContext(unsuppressedCtx);
    qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
    panel.onLoadOfflineCaptureClicked();
    QCOMPARE(panel.lastError(), -EINVAL);

    // R10-D0708-14 GUI helper: loadArlProfileFile(..., true) applies ARL profile to hardware
    auto bus = std::make_shared<GuiMockBus>();
    auto vrm = std::make_shared<GuiMockVrm>();
    auto ecSmb = std::make_shared<GuiMockSmbus>();
    bus->ocmbByCmd[0x80000014u] = TestOcmbReply(0u, 0u, 0x00000001u, false);
    bus->ocmbByCmd[0x80000026u] = TestOcmbReply(0u, 0u, 6u, false);
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString arlPath = tmpDir.filePath(QStringLiteral("gui_arl.sav"));
    QFile arlFile(arlPath);
    QVERIFY(arlFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
    arlFile.write(QByteArray("1310.0\n1340.0\n1160.0\n1200.0\n1820.0\n55.33\n44.50\n41.0\n"));
    arlFile.close();

    R9D08XocPmToolsPanel arlPanel(makeMockContext(bus, ecSmb));
    arlPanel.setCoreDescriptors(makeHybridCores());
    arlPanel.setVrmOverrides(vrm);
    arlPanel.setConfirmHook([](const QString &, const QString &) { return true; });
    QVERIFY(arlPanel.loadArlProfileFile(arlPath, true));
    QCOMPARE(arlPanel.lastError(), 0);
    QCOMPARE(bus->getMsr(0u, kMsrTurboRatioLimit), fillEightBytes(56u));
    QCOMPARE(bus->getMsr(0u, kMsrAtomTurboLimit), fillEightBytes(45u));
}

void R9D08GuiTest::amdHostIntelOnlyGuardsAndArcExempt() {
    auto amdBus = std::make_shared<GuiMockBus>();
    amdBus->setAmdCpuid();
    amdBus->setMsr(0u, kMsrSpecCtrl, 0x55ULL); // Canary: AMD IA32_SPEC_CTRL MUST NEVER be touched!
    auto ec = std::make_shared<GuiMockEc>();
    auto smbus = std::make_shared<GuiMockSmbus>();
    auto vrm = std::make_shared<GuiMockVrm>();
    auto writableIgcl = std::make_shared<GuiMockWritableIgcl>();

    R9PanelLiveContext amdCtx = makeMockContext(amdBus, smbus);
    amdCtx.transports.ec = ec;

    // 1. ZERO I/O in constructor (not even cpuid!)
    R9D08XocPmToolsPanel panel(amdCtx);
    panel.setCoreDescriptors(makeHybridCores());
    panel.setVrmOverrides(vrm, vrm);
    panel.setIgclAdapterOverride(writableIgcl);
    QCOMPARE(amdBus->totalOps, 0u);
    QCOMPARE(ec->stopCalls, 0u);
    QCOMPARE(smbus->readCount, 0u);
    QCOMPARE(vrm->readCount, 0u);

    // 2. Cancelled write dialogs MUST remain 0-I/O (not even cpuid!)
    panel.setConfirmHook([](const QString &, const QString &) { return false; });
    panel.findChild<QLineEdit *>("arlVcoreEdit")->setText(QStringLiteral("1300"));
    panel.findChild<QLineEdit *>("nvlVcoreEdit")->setText(QStringLiteral("1350"));
    panel.onPerfBiasApplyIntel();
    panel.onAdlApplyVoltages();
    panel.onHgsWriteRow();
    QCOMPARE(amdBus->totalOps, 0u);
    QCOMPARE(panel.lastError(), -ECANCELED);

    // 3. Confirmed live actions across ALL Intel-only tabs refuse with -ENODEV & 0 HW ops!
    panel.setConfirmHook([](const QString &, const QString &) { return true; });
    const auto assertRefused = [&panel](const char *label) {
        QVERIFY2(panel.lastError() == -ENODEV, label);
        QVERIFY2(panel.statusText().contains(QStringLiteral("AuthenticAMD")), label);
    };

    // ADL / ARL / GNR / NVL XOC (including onNvlRefreshVcore!)
    panel.onAdlStepPPlus();          assertRefused("onAdlStepPPlus");
    panel.onAdlStepEPlus();          assertRefused("onAdlStepEPlus");
    panel.onAdlStepRingPlus();       assertRefused("onAdlStepRingPlus");
    panel.onAdlApplyVoltages();      assertRefused("onAdlApplyVoltages");
    panel.onArlInit();               assertRefused("onArlInit");
    panel.onArlStepPPlus();          assertRefused("onArlStepPPlus");
    panel.onArlStepEPlus();          assertRefused("onArlStepEPlus");
    panel.onArlStepRingPlus();       assertRefused("onArlStepRingPlus");
    panel.onArlApplyVoltages();      assertRefused("onArlApplyVoltages");
    panel.onGnrInit();               assertRefused("onGnrInit");
    panel.onGnrStepCorePlus();       assertRefused("onGnrStepCorePlus");
    panel.onGnrStepRingPlus();       assertRefused("onGnrStepRingPlus");
    panel.onGnrApplyManualVoltages(); assertRefused("onGnrApplyManualVoltages");
    panel.onGnrApplyR23Config();     assertRefused("onGnrApplyR23Config");
    panel.onNvlInit();               assertRefused("onNvlInit");
    panel.onNvlRefreshVcore();       assertRefused("onNvlRefreshVcore");
    panel.onNvlStepPPlus();          assertRefused("onNvlStepPPlus");
    panel.onNvlStepEPlus();          assertRefused("onNvlStepEPlus");
    panel.onNvlStepRingPlus();       assertRefused("onNvlStepRingPlus");
    panel.onNvlApplyVoltages();      assertRefused("onNvlApplyVoltages");

    // PM0 / PM2 / PM3 + poll toggle refusals
    panel.onPm0Init();               assertRefused("onPm0Init");
    panel.onPm0SampleTick();         assertRefused("onPm0SampleTick");
    panel.onPm0TogglePoll(true);     assertRefused("onPm0TogglePoll");
    QVERIFY(!panel.pm0Timer()->isActive());
    panel.onPm2SampleTick();         assertRefused("onPm2SampleTick");
    panel.onPm2TogglePoll(true);     assertRefused("onPm2TogglePoll");
    QVERIFY(!panel.pm2Timer()->isActive());
    panel.onPm3Init();               assertRefused("onPm3Init");
    panel.onPm3SampleTick();         assertRefused("onPm3SampleTick");
    panel.onPm3TogglePoll(true);     assertRefused("onPm3TogglePoll");
    QVERIFY(!panel.pm3Timer()->isActive());

    // P0 PerfBias (MSR 0x48 IA32_SPEC_CTRL hazard!)
    panel.onPerfBiasReadIntel();     assertRefused("onPerfBiasReadIntel");
    panel.onPerfBiasApplyIntel();    assertRefused("onPerfBiasApplyIntel");
    panel.onPerfBiasApplyArl();      assertRefused("onPerfBiasApplyArl");
    panel.onPerfBiasApplyGnr();      assertRefused("onPerfBiasApplyGnr");
    QCOMPARE(amdBus->getMsr(0u, kMsrSpecCtrl), static_cast<std::uint64_t>(0x55ULL));

    // HGS & PerfMetrics
    panel.onHgsProbeSupport();       assertRefused("onHgsProbeSupport");
    panel.onHgsReadRow();            assertRefused("onHgsReadRow");
    panel.onHgsReadAllRows();        assertRefused("onHgsReadAllRows");
    panel.onHgsWriteRow();           assertRefused("onHgsWriteRow");
    panel.onPerfMetricsCheckAvail(); assertRefused("onPerfMetricsCheckAvail");
    panel.onPerfMetricsEnable();     assertRefused("onPerfMetricsEnable");
    panel.onPerfMetricsDisable();    assertRefused("onPerfMetricsDisable");
    panel.onPerfMetricsSample();     assertRefused("onPerfMetricsSample");
    panel.onPerfMetricsTogglePoll(true); assertRefused("onPerfMetricsTogglePoll");
    QVERIFY(!panel.perfMetricTimer()->isActive());

    // HEDT Skew & FreqValid
    panel.onHedtApplyVoltageSkew();  assertRefused("onHedtApplyVoltageSkew");
    panel.onHedtApplyRatioSkew();    assertRefused("onHedtApplyRatioSkew");
    panel.onFreqValidInit();         assertRefused("onFreqValidInit");
    panel.onFreqValidApply();        assertRefused("onFreqValidApply");
    panel.onFreqValidCloseRestore(); assertRefused("onFreqValidCloseRestore");

    // GNR-SP report generation & Launch Audit on AMD bus perform ZERO MSR/OCMB ops!
    panel.findChild<QCheckBox *>("repGnrSpCheck")->setChecked(true);
    panel.onIntelReportGenerate();
    panel.findChild<QComboBox *>("launchPlatformCombo")->setCurrentIndex(0);
    panel.onLaunchAuditRun();
    QTableWidget *hedtTbl = panel.tableForTab(R9D08XocPmToolsPanel::TabHedtTools);
    QCOMPARE(hedtTbl->item(2, 1)->text(), QStringLiteral("false")); // HGS refused
    QCOMPARE(hedtTbl->item(2, 4)->text(), QString::number(-ENODEV));
    QCOMPARE(hedtTbl->item(3, 1)->text(), QStringLiteral("false")); // Perf_Metrics refused
    QCOMPARE(hedtTbl->item(3, 4)->text(), QString::number(-ENODEV));

    // Strict ZERO hardware I/O across ALL Intel-only slots on AMD!
    QCOMPARE(amdBus->nonCpuidOps, 0u);
    QCOMPARE(amdBus->msrReads, 0u);
    QCOMPARE(amdBus->msrWrites, 0u);
    QCOMPARE(amdBus->ocmbReads, 0u);
    QCOMPARE(amdBus->ocmbWrites.size(), static_cast<std::size_t>(0u));
    QCOMPARE(vrm->readCount, 0u);
    QCOMPARE(vrm->writeHistory.size(), static_cast<std::size_t>(0u));
    QCOMPARE(ec->stopCalls, 0u);
    QCOMPARE(ec->startCalls, 0u);
    QCOMPARE(smbus->readCount, 0u);
    QCOMPARE(smbus->byteWrites.size(), static_cast<std::size_t>(0u));
    QCOMPARE(smbus->wordWrites.size(), static_cast<std::size_t>(0u));

    // 4. Active polling timers stop cleanly when a live tick hits -ENODEV!
    auto intelBus = std::make_shared<GuiMockBus>();
    intelBus->setIntelCpuid();
    intelBus->ocmbByCmd[0x80000026u] = TestOcmbReply(0u, 0u, 0u, false);
    panel.setLiveContext(makeMockContext(intelBus, smbus));
    panel.onPm0TogglePoll(true);
    panel.onPm2TogglePoll(true);
    panel.onPm3TogglePoll(true);
    panel.onPerfMetricsTogglePoll(true);
    QVERIFY(panel.pm0Timer()->isActive());
    QVERIFY(panel.pm2Timer()->isActive());
    QVERIFY(panel.pm3Timer()->isActive());
    QVERIFY(panel.perfMetricTimer()->isActive());

    panel.setLiveContext(amdCtx);
    panel.onPm0SampleTick();
    QVERIFY(!panel.pm0Timer()->isActive());
    QCOMPARE(panel.lastError(), -ENODEV);
    panel.onPm2SampleTick();
    QVERIFY(!panel.pm2Timer()->isActive());
    QCOMPARE(panel.lastError(), -ENODEV);
    panel.onPm3SampleTick();
    QVERIFY(!panel.pm3Timer()->isActive());
    QCOMPARE(panel.lastError(), -ENODEV);
    panel.onPerfMetricsSample();
    QVERIFY(!panel.perfMetricTimer()->isActive());
    QCOMPARE(panel.lastError(), -ENODEV);
    QVERIFY(!panel.isPollingActive());
    QCOMPARE(amdBus->nonCpuidOps, 0u);

    // 5. ARC OC MUST remain 100% EXEMPT on AMD hosts!
    panel.onArcOcInit();
    QCOMPARE(panel.lastError(), 0);
    QVERIFY(panel.arcOcTool().initialized());
    panel.onArcOcRefresh();
    QCOMPARE(panel.lastError(), 0);
    panel.onArcOcApply();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(writableIgcl->applyCalls, 1u);
    panel.onArcOcClose();
    QCOMPARE(panel.lastError(), 0);
    QCOMPARE(writableIgcl->closeCalls, 1u);

    // 6. Positive GenuineIntel CPUID check confirms Intel hosts proceed normally
    panel.setLiveContext(makeMockContext(intelBus, smbus));
    panel.onHgsProbeSupport();
    QCOMPARE(panel.lastError(), 0);
    panel.onPerfBiasReadIntel();
    QCOMPARE(panel.lastError(), 0);
}

void R9D08GuiTest::r16Pm0LiveRaplAndIntelGenGuards() {
    // 1. PM0 spinbox range/decimals/default (0.00006104, NOT 0.0625), MSR 0x606 auto-populate,
    //    real dtSec power readout, and auto-init on onPm0TogglePoll(true) with ZERO ctor I/O!
    {
        auto sprBus = std::make_shared<GuiMockBus>();
        sprBus->setIntelCpuidLeaf1(0x000806F8u); // SPR-WS 06_8F
        sprBus->setMsr(0u, kMsrUcodeRev, 0x000002B0ULL << 32);
        sprBus->setMsr(0u, kMsrRaplPowerUnit, 0x00000000000a0e03ULL); // ESU=14 -> 2^-14 J
        sprBus->setMsr(0u, kMsrPkgEnergyStatus, 0x00000000e59730dbULL);
        sprBus->setMsr(0u, kMsrPerfStatus, (10240ULL << 32) | (48ULL << 8));
        sprBus->setMsr(0u, kMsrThermStatus, 35ULL << 16);

        R9D08XocPmToolsPanel panel(makeMockContext(sprBus));
        QCOMPARE(sprBus->totalOps, 0u); // ZERO constructor I/O!

        QDoubleSpinBox *unitSpin = panel.findChild<QDoubleSpinBox *>("pm0EnergyUnitSpin");
        QVERIFY(unitSpin != nullptr);
        QCOMPARE(unitSpin->decimals(), 8);
        QVERIFY(unitSpin->minimum() <= 0.00000001 + 1e-12);
        QVERIFY(std::fabs(unitSpin->value() - 0.00006104) < 1e-8);

        // Manually scramble spinbox to 0.5, then verify onPm0Init() auto-populates from MSR 0x606!
        unitSpin->setValue(0.5);
        panel.onPm0Init();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(std::fabs(unitSpin->value() - 0.00006104) < 1e-8);
        QLabel *pm0Summary = panel.findChild<QLabel *>("pm0SummaryLabel");
        QVERIFY(pm0Summary != nullptr);
        QVERIFY(pm0Summary->text().contains(QStringLiteral("ESU=14")));
        QVERIFY(pm0Summary->text().contains(QStringLiteral("61.04 uJ")));

        // Advance GuiTestClock 271.773 ms and tick -> ~474.8 W!
        sprBus->clk.delayUs(271773u);
        sprBus->setMsr(0u, kMsrPkgEnergyStatus, 0x00000000e5b772cfULL);
        panel.onPm0SampleTick();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(pm0Summary->text().contains(QStringLiteral("PkgPower=474.")));

        // Fresh panel: onPm0TogglePoll(true) auto-initializes PM0 (MSR 0x606 + baseline timestamp)
        R9D08XocPmToolsPanel pollPanel(makeMockContext(sprBus));
        QCOMPARE(pollPanel.pm0Monitor().timerActive(), false);
        pollPanel.findChild<QDoubleSpinBox *>("pm0EnergyUnitSpin")->setValue(0.25);
        pollPanel.onPm0TogglePoll(true);
        QCOMPARE(pollPanel.lastError(), 0);
        QVERIFY(pollPanel.pm0Monitor().timerActive());
        QVERIFY(pollPanel.pm0Timer()->isActive());
        QVERIFY(std::fabs(pollPanel.findChild<QDoubleSpinBox *>("pm0EnergyUnitSpin")->value() - 0.00006104) < 1e-8);
        pollPanel.onPm0TogglePoll(false);
    }

    // 2. D08 GUI Intel-gen guards on SPR-WS (06_8F = 0x000806F8) -> -ENODEV & 0 HW ops!
    {
        auto sprBus = std::make_shared<GuiMockBus>();
        sprBus->setIntelCpuidLeaf1(0x000806F8u);
        sprBus->setMsr(0u, kMsrSpecCtrl, 0x05ULL);
        sprBus->setMsr(0u, kMsrCorePllRatioVolt, (500ULL << 16) | 330ULL); // Canary: MUST NOT be read!
        sprBus->setMsr(0u, kMsrPerfStatus, (10240ULL << 32) | (52ULL << 8));
        sprBus->setMsr(0u, kMsrThermStatus, 35ULL << 16);

        auto ec = std::make_shared<GuiMockEc>();
        auto smbus = std::make_shared<GuiMockSmbus>();
        auto vrm = std::make_shared<GuiMockVrm>();
        auto memCfg = std::make_shared<GuiMockMemCfg>();
        auto writableIgcl = std::make_shared<GuiMockWritableIgcl>();

        R9PanelLiveContext sprCtx = makeMockContext(sprBus, smbus);
        sprCtx.transports.ec = ec;

        R9D08XocPmToolsPanel panel(sprCtx);
        panel.setCoreDescriptors(makeHybridCores());
        panel.setVrmOverrides(vrm, vrm);
        panel.setMemCfgSeamOverride(memCfg);
        panel.setIgclAdapterOverride(writableIgcl);
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        QCOMPARE(sprBus->totalOps, 0u);

        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString adlPath = tmpDir.filePath(QStringLiteral("spr_adl.sav"));
        const QString arlPath = tmpDir.filePath(QStringLiteral("spr_arl.sav"));
        const QString nvlPath = tmpDir.filePath(QStringLiteral("spr_nvl.sav"));
        QVERIFY(panel.saveAdlProfileFile(adlPath));
        QVERIFY(panel.saveArlProfileFile(arlPath));
        QVERIFY(panel.saveNvlProfileFile(nvlPath));
        // Offline loads stay exempt!
        QVERIFY(panel.loadAdlProfileFile(adlPath, false));
        QVERIFY(panel.loadArlProfileFile(arlPath, false));
        // Offline previews stay exempt!
        panel.onGnrPreviewR23Curve();
        QCOMPARE(panel.lastError(), 0);
        panel.onPerfBiasPreviewGnr();
        QCOMPARE(panel.lastError(), 0);

        panel.findChild<QLineEdit *>("arlVcoreEdit")->setText(QStringLiteral("1300"));
        panel.findChild<QLineEdit *>("nvlVcoreEdit")->setText(QStringLiteral("1350"));

        const auto assertSprRefused = [&panel](const char *label) {
            QVERIFY2(panel.lastError() == -ENODEV, label);
            QVERIFY2(panel.statusText().contains(QStringLiteral("SPR")), label);
        };

        panel.onAdlStepPPlus();          assertSprRefused("onAdlStepPPlus");
        panel.onAdlStepEPlus();          assertSprRefused("onAdlStepEPlus");
        panel.onAdlStepRingPlus();       assertSprRefused("onAdlStepRingPlus");
        panel.onAdlApplyVoltages();      assertSprRefused("onAdlApplyVoltages");
        QVERIFY(!panel.loadAdlProfileFile(adlPath, true));
        assertSprRefused("loadAdlProfileFile(apply=true)");

        panel.onArlInit();               assertSprRefused("onArlInit");
        panel.onArlStepPPlus();          assertSprRefused("onArlStepPPlus");
        panel.onArlStepEPlus();          assertSprRefused("onArlStepEPlus");
        panel.onArlStepRingPlus();       assertSprRefused("onArlStepRingPlus");
        panel.onArlApplyVoltages();      assertSprRefused("onArlApplyVoltages");
        QVERIFY(!panel.loadArlProfileFile(arlPath, true));
        assertSprRefused("loadArlProfileFile(apply=true)");

        panel.onGnrInit();               assertSprRefused("onGnrInit");
        panel.onGnrStepCorePlus();       assertSprRefused("onGnrStepCorePlus");
        panel.onGnrStepRingPlus();       assertSprRefused("onGnrStepRingPlus");
        panel.onGnrApplyManualVoltages(); assertSprRefused("onGnrApplyManualVoltages");
        panel.onGnrApplyR23Config();     assertSprRefused("onGnrApplyR23Config");

        panel.onNvlInit();               assertSprRefused("onNvlInit");
        panel.onNvlRefreshVcore();       assertSprRefused("onNvlRefreshVcore");
        panel.onNvlStepPPlus();          assertSprRefused("onNvlStepPPlus");
        panel.onNvlStepEPlus();          assertSprRefused("onNvlStepEPlus");
        panel.onNvlStepRingPlus();       assertSprRefused("onNvlStepRingPlus");
        panel.onNvlApplyVoltages();      assertSprRefused("onNvlApplyVoltages");
        QVERIFY(!panel.loadNvlProfileFile(nvlPath));
        assertSprRefused("loadNvlProfileFile");

        panel.onPerfBiasApplyGnr();      assertSprRefused("onPerfBiasApplyGnr");

        // Strict ZERO hardware ops across ALL SPR-WS refusals!
        QCOMPARE(sprBus->nonCpuidOps, 0u);
        QCOMPARE(vrm->readCount, 0u);
        QCOMPARE(vrm->writeHistory.size(), static_cast<std::size_t>(0u));
        QCOMPARE(ec->stopCalls, 0u);
        QCOMPARE(smbus->readCount, 0u);
        QCOMPARE(memCfg->maxOutCalls, 0u);

        // Exempt Intel/ARL PerfBias, PM3 (MSR 0x198 fallback), and Arc OC all SUCCEED on SPR-WS!
        panel.onPerfBiasReadIntel();     QCOMPARE(panel.lastError(), 0);
        panel.onPerfBiasApplyIntel();    QCOMPARE(panel.lastError(), 0);
        panel.onPerfBiasApplyArl();      QCOMPARE(panel.lastError(), 0);

        sprBus->clearCounters();
        panel.onPm3Init();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(!panel.pm3Monitor().usesMsr196FastPath());
        panel.onPm3SampleTick();
        QCOMPARE(panel.lastError(), 0);
        for (std::size_t i = 0; i < sprBus->msrReadRegs.size(); ++i) {
            QVERIFY(sprBus->msrReadRegs[i] != kMsrCorePllRatioVolt);
        }

        panel.onArcOcInit();             QCOMPARE(panel.lastError(), 0);
        panel.onArcOcApply();            QCOMPARE(panel.lastError(), 0);
        panel.onArcOcClose();

        // Positive matching gens: ADL allows ADL XOC, GNR allows GNR-SP PerfBias
        auto adlBus = std::make_shared<GuiMockBus>();
        adlBus->setIntelCpuidLeaf1(0x000B0671u);
        panel.setLiveContext(makeMockContext(adlBus, smbus));
        panel.onAdlStepEPlus();          QCOMPARE(panel.lastError(), 0);
        panel.onArlInit();               QCOMPARE(panel.lastError(), -ENODEV);

        auto gnrBus = std::make_shared<GuiMockBus>();
        gnrBus->setIntelCpuidLeaf1(0x000A06D1u);
        panel.setLiveContext(makeMockContext(gnrBus, smbus));
        panel.onPerfBiasApplyGnr();      QCOMPARE(panel.lastError(), 0);
        panel.onNvlInit();               QCOMPARE(panel.lastError(), -ENODEV);
    }
}

QTEST_MAIN(R9D08GuiTest)
#include "r9_d08_gui_test.moc"
