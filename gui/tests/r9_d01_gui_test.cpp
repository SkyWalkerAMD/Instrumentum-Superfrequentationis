// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d01_live_panels_widget.h"

#include "core/r9_parity_catalog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFile>
#include <QFrame>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSlider>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest/QtTest>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

class VirtualTestClock final : public R8Clock {
public:
    std::atomic<std::uint64_t> now{1000u};
    std::uint64_t nowUs() const override { return now.load(); }
    int delayUs(std::uint32_t us) override {
        now.fetch_add(us);
        return 0;
    }
};

class CountingLowLevelBus final : public R8LowLevelBus {
public:
    explicit CountingLowLevelBus(std::shared_ptr<R8Clock> clk) : clock_(std::move(clk)) {}
    std::atomic<unsigned> opCount{0};
    std::uint64_t lastMemAddr = 0;

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override { ++opCount; out = 0; return 0; }
    int ioWrite(std::uint16_t, int, std::uint32_t) override { ++opCount; return 0; }
    int ecRead(std::uint8_t, std::uint8_t &out) override { ++opCount; out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { ++opCount; return 0; }
    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        ++opCount;
        lastMemAddr = phys;
        out = 0;
        return 0;
    }
    int memWrite(std::uint64_t phys, int, std::uint64_t) override {
        ++opCount;
        lastMemAddr = phys;
        return 0;
    }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t &out) override {
        ++opCount;
        out = 0;
        return 0;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
        ++opCount;
        return 0;
    }
    int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { ++opCount; out = 0; return 0; }
    int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { ++opCount; return 0; }
    CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { ++opCount; return CpuIdReply(); }
    R8Clock &clock() override { return *clock_; }

private:
    std::shared_ptr<R8Clock> clock_;
};

// Unified mock EC transport supporting banked EC RAM (Mount Compass, Force Sensor)
// AND EC page-0 SMBus mailbox (AM5 Tuners, TR5 VRM0/VRM1).
class D01MockEc final : public R8EcTransport {
public:
    mutable std::mutex mu;
    std::array<std::array<std::uint8_t, 256>, 8> pages;
    std::map<std::uint32_t, std::array<std::uint8_t, 4>> regs;
    std::map<std::uint32_t, std::uint16_t> mfrSubs;
    std::vector<std::array<std::uint8_t, 4> > cdWriteLog;
    std::uint8_t activePage = 0;
    std::uint8_t lastSub = 0;
    std::atomic<unsigned> readCount{0};
    std::atomic<unsigned> writeCount{0};
    std::atomic<unsigned> stopCount{0};
    std::atomic<unsigned> startCount{0};
    std::atomic<int> failReadErr{0};

    D01MockEc() {
        for (std::size_t i = 0; i < pages.size(); ++i) pages[i].fill(0);
    }

    void setByte(std::uint8_t bank, std::uint8_t off, std::uint8_t val) {
        std::lock_guard<std::mutex> lock(mu);
        pages[bank][off] = val;
    }

    std::uint8_t getByte(std::uint8_t bank, std::uint8_t off) const {
        std::lock_guard<std::mutex> lock(mu);
        return pages[bank][off];
    }

    void setRegByte(std::uint8_t bank, std::uint8_t addr, std::uint8_t reg, std::uint8_t v) {
        std::lock_guard<std::mutex> lock(mu);
        regs[(static_cast<std::uint32_t>(bank) << 16) | (static_cast<std::uint32_t>(addr) << 8) | reg][0] = v;
    }

    void setRegWord(std::uint8_t page, std::uint8_t addr, std::uint8_t reg, std::uint16_t v) {
        std::lock_guard<std::mutex> lock(mu);
        const std::uint32_t k = (static_cast<std::uint32_t>(page) << 16) | (static_cast<std::uint32_t>(addr) << 8) | reg;
        regs[k][0] = static_cast<std::uint8_t>(v & 0xffu);
        regs[k][1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
    }

    void setMfrSub(std::uint8_t page, std::uint8_t addr, std::uint8_t sub, std::uint16_t v) {
        std::lock_guard<std::mutex> lock(mu);
        mfrSubs[(static_cast<std::uint32_t>(page) << 16) | (static_cast<std::uint32_t>(addr) << 8) | sub] = v;
    }

    unsigned totalIoCount() const {
        return readCount.load() + writeCount.load() + stopCount.load() + startCount.load();
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        ++readCount;
        out = 0;
        const int err = failReadErr.load();
        if (err != 0) return err;
        std::lock_guard<std::mutex> lock(mu);
        if (bank == 0u && offset == 0x01u) {
            out = 0x80u;
            return 0;
        }
        out = (bank < pages.size()) ? pages[bank][offset] : 0u;
        return 0;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ++writeCount;
        std::lock_guard<std::mutex> lock(mu);
        if (bank < pages.size()) {
            pages[bank][offset] = value;
            if (bank == 0u && offset == 0x00u) handleSmbLocked(value);
        }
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
        if (rc == 0) {
            rc = writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                                static_cast<std::uint8_t>(value & 0xffu));
        }
        return rc;
    }

    int stopEc() override {
        ++stopCount;
        std::lock_guard<std::mutex> lock(mu);
        pages[4][0] = 0u;
        return 0;
    }

    int startEc() override {
        ++startCount;
        std::lock_guard<std::mutex> lock(mu);
        pages[4][0] = 2u;
        return 0;
    }

    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOTSUP; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOTSUP; }

private:
    void handleSmbLocked(std::uint8_t op) {
        const std::uint8_t addr = pages[0][0x02];
        const std::uint8_t reg = pages[0][0x03];
        const std::uint8_t mux = pages[0][0x28];
        const std::uint8_t bank = (mux != 0u) ? mux : activePage;
        const std::uint32_t key = (static_cast<std::uint32_t>(bank) << 16) |
                                  (static_cast<std::uint32_t>(addr) << 8) | reg;
        if (op == 0x06u) {
            if (reg == 0x00u) activePage = pages[0][0x04];
            regs[key][0] = pages[0][0x04];
        } else if (op == 0x07u) {
            pages[0][0x04] = regs.count(key) ? regs[key][0] : 0u;
        } else if (op == 0x08u) {
            regs[key][0] = pages[0][0x04];
            regs[key][1] = pages[0][0x05];
        } else if (op == 0x09u) {
            pages[0][0x04] = regs.count(key) ? regs[key][0] : 0u;
            pages[0][0x05] = regs.count(key) ? regs[key][1] : 0u;
        } else if (op == 0x0Au && reg == 0xCDu) {
            cdWriteLog.push_back(std::array<std::uint8_t, 4>{{
                pages[0][0x04], pages[0][0x05], pages[0][0x06], pages[0][0x07]
            }});
            if (pages[0][0x04] == 0x01u) {
                const std::uint32_t mk = (static_cast<std::uint32_t>(activePage) << 16) |
                                         (static_cast<std::uint32_t>(addr) << 8) | pages[0][0x05];
                mfrSubs[mk] = static_cast<std::uint16_t>(pages[0][0x06] | (pages[0][0x07] << 8));
            } else if (pages[0][0x04] == 0x00u && pages[0][0x05] != 0x00u) {
                lastSub = pages[0][0x05];
            }
        } else if (op == 0x0Bu && reg == 0xCDu) {
            const std::uint32_t mk = (static_cast<std::uint32_t>(activePage) << 16) |
                                     (static_cast<std::uint32_t>(addr) << 8) | lastSub;
            const std::uint16_t v = mfrSubs.count(mk) ? mfrSubs[mk] : 0u;
            pages[0][0x04] = 0x00u;
            pages[0][0x05] = lastSub;
            pages[0][0x06] = static_cast<std::uint8_t>(v & 0xffu);
            pages[0][0x07] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
        }
    }
};

// Unified mock SMBus/I2C transport supporting GPT MB, NVL MB3, and DRAM RGB.
class D01MockSmbus final : public R8SmbusI2cTransport {
public:
    std::map<std::uint8_t, std::uint8_t> pages;
    std::map<std::uint32_t, std::uint8_t> bytes;
    std::map<std::uint32_t, std::uint16_t> words;
    std::map<std::uint32_t, std::uint32_t> dwords;
    std::map<std::uint8_t, R8BusProbeStatus> probes;
    std::map<std::uint8_t, bool> auraDevices;
    bool defaultProbeHit = true;
    int failWriteAddr = -1;
    int failWriteErr = -EIO;
    std::vector<std::uint8_t> rgbDataWrites;
    std::atomic<unsigned> sendByte0x81Writes{0};
    std::atomic<unsigned> sendByte0x80Writes{0};
    std::atomic<unsigned> vrm0xEfInitWrites{0};
    std::atomic<unsigned> probeCount{0};
    std::atomic<unsigned> readCount{0};
    std::atomic<unsigned> writeCount{0};

    static std::uint32_t key(std::uint8_t addr, std::uint8_t page, std::uint8_t cmd) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) |
               static_cast<std::uint32_t>(cmd);
    }

    std::uint8_t curPage(std::uint8_t addr) const {
        const auto it = pages.find(addr);
        return (it != pages.end()) ? it->second : 0u;
    }

    unsigned totalIoCount() const {
        return probeCount.load() + readCount.load() + writeCount.load();
    }

    R8BusProbeStatus probeAddress(std::uint8_t addr, R8BusStatus *diag) override {
        ++probeCount;
        if (diag) *diag = R8BusStatus{};
        const auto it = probes.find(addr);
        if (it != probes.end()) return it->second;
        return defaultProbeHit ? R8BusProbeStatus::Hit : R8BusProbeStatus::Miss;
    }

    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *diag) override {
        ++readCount;
        if (diag) *diag = R8BusStatus{};
        if (!auraDevices.empty()) {
            const auto ait = auraDevices.find(addr);
            if (ait != auraDevices.end()) {
                out = ait->second ? 0x5au : 0u;
                return ait->second ? 0 : -ENXIO;
            }
        }
        const auto it = bytes.find(key(addr, curPage(addr), cmd));
        if (it != bytes.end()) {
            out = it->second;
            return 0;
        }
        const auto it0 = bytes.find(key(addr, 0u, cmd));
        out = (it0 != bytes.end()) ? it0->second : 0u;
        return 0;
    }

    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *diag) override {
        ++writeCount;
        if (diag) *diag = R8BusStatus{};
        if (failWriteAddr == static_cast<int>(addr)) {
            if (diag) diag->error = failWriteErr;
            return failWriteErr;
        }
        if (addr >= 0xe0u && addr <= 0xefu) {
            if (cmd == 0x01u) rgbDataWrites.push_back(val);
            if (cmd == 0x81u && val == 0x00u) ++sendByte0x81Writes;
            if (cmd == 0x80u && val == 0x00u) ++sendByte0x80Writes;
        }
        if (addr == 0x40u && cmd == 0xefu && val == 0x00u) {
            ++vrm0xEfInitWrites;
        }
        if (cmd == 0x00u && (addr == 0x40u || addr == 0x42u || addr == 0x48u)) {
            pages[addr] = val;
            return 0;
        }
        bytes[key(addr, curPage(addr), cmd)] = val;
        return 0;
    }

    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out, R8BusStatus *diag) override {
        ++readCount;
        if (diag) *diag = R8BusStatus{};
        const auto it = words.find(key(addr, curPage(addr), cmd));
        out = (it != words.end()) ? it->second : 0u;
        return 0;
    }

    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val, R8BusStatus *diag) override {
        ++writeCount;
        if (diag) *diag = R8BusStatus{};
        if (failWriteAddr == static_cast<int>(addr)) {
            if (diag) diag->error = failWriteErr;
            return failWriteErr;
        }
        words[key(addr, curPage(addr), cmd)] = val;
        return 0;
    }

    int readBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
        ++readCount;
        if (diag) *diag = R8BusStatus{};
        if (!cmd || cmdLen < 1u || !out || outLen != 4u) return -EINVAL;
        const auto it = dwords.find(key(addr, curPage(addr), cmd[0]));
        const std::uint32_t v = (it != dwords.end()) ? it->second : 0u;
        out[0] = static_cast<std::uint8_t>(v & 0xffu);
        out[1] = static_cast<std::uint8_t>((v >> 8) & 0xffu);
        out[2] = static_cast<std::uint8_t>((v >> 16) & 0xffu);
        out[3] = static_cast<std::uint8_t>((v >> 24) & 0xffu);
        return 0;
    }

    int writeBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) override {
        ++writeCount;
        if (diag) *diag = R8BusStatus{};
        if (!cmd || cmdLen < 1u || !data || dataLen != 4u) return -EINVAL;
        const std::uint32_t v = static_cast<std::uint32_t>(data[0]) |
                                (static_cast<std::uint32_t>(data[1]) << 8) |
                                (static_cast<std::uint32_t>(data[2]) << 16) |
                                (static_cast<std::uint32_t>(data[3]) << 24);
        dwords[key(addr, curPage(addr), cmd[0])] = v;
        return 0;
    }

    int resetController() override { return 0; }
};

void seedGptBus(D01MockSmbus &smbus) {
    smbus.words[D01MockSmbus::key(0x42u, 0u, 0x5fu)] = 0x0200u;
    smbus.words[D01MockSmbus::key(0x42u, 0u, 0x21u)] = 240u; // 1200 mV
    smbus.words[D01MockSmbus::key(0x48u, 0u, 0x62u)] = 0x5007u;
    smbus.words[D01MockSmbus::key(0x48u, 0u, 0x21u)] = 191u; // 1200 mV
    smbus.words[D01MockSmbus::key(0x42u, 0u, 0x2bu)] = 0x0064u; // VMin 500
    smbus.words[D01MockSmbus::key(0x42u, 0u, 0x24u)] = 0x0050u; // VMax 1600
    smbus.bytes[D01MockSmbus::key(0x28u, 0u, 0x01u)] = 0x80u;   // 1V8 1800
}

void seedNvlBus(D01MockSmbus &vrm, D01MockSmbus &aux) {
    vrm.words[D01MockSmbus::key(0x40u, 0u, 0xcfu)] = 0x0800u;
    vrm.words[D01MockSmbus::key(0x40u, 0u, 0x21u)] = 211u; // 1300
    vrm.words[D01MockSmbus::key(0x40u, 1u, 0xcfu)] = 0x0800u;
    vrm.words[D01MockSmbus::key(0x40u, 1u, 0x21u)] = 151u; // 1000
    vrm.words[D01MockSmbus::key(0x40u, 2u, 0xcfu)] = 0x0800u;
    vrm.words[D01MockSmbus::key(0x40u, 2u, 0x21u)] = 191u; // 1200
    vrm.words[D01MockSmbus::key(0x40u, 0x51u, 0x02u)] = 0x0060u; // LL=4
    vrm.words[D01MockSmbus::key(0x40u, 0x55u, 0x02u)] = 0x007cu; // LL=5
    vrm.bytes[D01MockSmbus::key(0x40u, 0x52u, 0x64u)] = 50u; // 200A
    vrm.bytes[D01MockSmbus::key(0x40u, 0x56u, 0x64u)] = 25u; // 100A
    aux.bytes[D01MockSmbus::key(0x20u, 0u, 1u)] = 0x85u; // VNNAON = 820
    aux.bytes[D01MockSmbus::key(0x20u, 0u, 2u)] = 0x85u; // VCCIO = 1300
    aux.bytes[D01MockSmbus::key(0x20u, 0u, 3u)] = 0x82u; // MC Volt = 1080
    aux.bytes[D01MockSmbus::key(0x22u, 0u, 1u)] = 0x03u; // 1.8V_CPU = 1830
    aux.bytes[D01MockSmbus::key(0x22u, 0u, 2u)] = 0x81u; // 1.8V_Quiet = 1790
    aux.bytes[D01MockSmbus::key(0x22u, 0u, 3u)] = 0x05u; // 1.8V_SOC = 1850
    aux.bytes[D01MockSmbus::key(0x2au, 0u, 1u)] = 0x02u; // 0.85V = 870
    aux.bytes[D01MockSmbus::key(0x2au, 0u, 2u)] = 0x04u; // 1.8V_A = 1840
    aux.bytes[D01MockSmbus::key(0x2au, 0u, 3u)] = 0x83u; // 1.25V = 1220
}

} // namespace

class R9D01GuiTest : public QObject {
    Q_OBJECT
private slots:
    void testCatalogParityAndZeroIoInCtors();
    void testGptMbHostLiveOfflineAndConfirmGate();
    void testNvlMb3I2cAndEcSmbHostsLiveVroMmioAndOffline();
    void testMountCompassHostReadOnlyPollSpecAndOffline();
    void testForceSensorHostPollSpecLedAndOffline();
    void testDramRgbHostProbeApplyDarkConfirmAndOffline();
    void testAm5TunersHostRefreshMetaApplyAndOffline();
    void testTr5Vrm0AndVrm1HostsInitRefreshApplyAndOffline();
    void testIntelOnlyAmdGuards();
    void testMountCompassAndForceSensorSentinelsAndDmiGate();
    void testAmdOnlyIntelGuardsAndEnsureMbSmb();
};

void R9D01GuiTest::testCatalogParityAndZeroIoInCtors() {
    auto clk = std::make_shared<VirtualTestClock>();
    auto bus = std::make_shared<CountingLowLevelBus>(clk);
    auto ec = std::make_shared<D01MockEc>();
    auto ecSmb = std::make_shared<D01MockSmbus>();
    auto mbSmb = std::make_shared<D01MockSmbus>();
    auto nvlI2c = std::make_shared<D01MockSmbus>();

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.clock = clk;
    ctx.transports.lowLevel = bus;
    ctx.transports.ec = ec;
    ctx.transports.ecSmbus = ecSmb;
    ctx.transports.mbSmb = mbSmb;
    ctx.transports.nvlI2c = nvlI2c;

    QTabWidget tabs;
    addR9D01Tabs(&tabs, ctx);

    const auto catalogD01 = listR9ParityByDomain("D01");
    QCOMPARE(catalogD01.size(), static_cast<std::size_t>(9u));
    QCOMPARE(tabs.count(), 9);

    // STRICT INVARIANT: ZERO hardware I/O or active timers during construction of ALL 9 panels!
    QCOMPARE(bus->opCount.load(), 0u);
    QCOMPARE(ec->totalIoCount(), 0u);
    QCOMPARE(ecSmb->totalIoCount(), 0u);
    QCOMPARE(mbSmb->totalIoCount(), 0u);

    // W-01 & W-04 regressions: R9SimpleCurveWidget supports qobject_cast (Q_OBJECT),
    // and r9DialogsSuppressed(false) honors OCTOOL_SUPPRESS_DIALOGS=1 env var.
    R9SimpleCurveWidget curve;
    QObject *curveObj = &curve;
    QVERIFY(qobject_cast<R9SimpleCurveWidget *>(curveObj) == &curve);
    const QByteArray prevEnv = qgetenv("OCTOOL_SUPPRESS_DIALOGS");
    qputenv("OCTOOL_SUPPRESS_DIALOGS", "1");
    QVERIFY(r9DialogsSuppressed(false));
    auto *gptHost = tabs.findChild<R9D01GptMbHost *>(QStringLiteral("r9D01GptMbPanel"));
    QVERIFY(gptHost != nullptr);
    gptHost->setSuppressDialogs(false);
    if (prevEnv.isEmpty()) qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
    else qputenv("OCTOOL_SUPPRESS_DIALOGS", prevEnv);
    QCOMPARE(nvlI2c->totalIoCount(), 0u);

    for (int i = 0; i < tabs.count(); ++i) {
        QWidget *w = tabs.widget(i);
        QVERIFY(w != nullptr);
        const QString expectedObj = QString::fromStdString(catalogD01[static_cast<std::size_t>(i)]->guiObjectName);
        QCOMPARE(w->objectName(), expectedObj);
        QVERIFY(findR9ParityByGuiObject(w->objectName().toStdString()) != nullptr);

        const QList<QTimer *> timers = w->findChildren<QTimer *>();
        for (int t = 0; t < timers.size(); ++t) {
            QVERIFY2(!timers.at(t)->isActive(), qPrintable(w->objectName()));
        }
    }

    // Detached (all-null transports) construction must also succeed cleanly with zero crashes.
    R9PanelLiveContext detached;
    detached.suppressDialogs = true;
    QTabWidget detachedTabs;
    addR9D01Tabs(&detachedTabs, detached);
    QCOMPARE(detachedTabs.count(), 9);
}

void R9D01GuiTest::testGptMbHostLiveOfflineAndConfirmGate() {
    auto ec = std::make_shared<D01MockEc>();
    auto ecSmb = std::make_shared<D01MockSmbus>();
    seedGptBus(*ecSmb);

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.ec = ec;
    ctx.transports.ecSmbus = ecSmb;

    R9D01GptMbHost host(ctx);
    QCOMPARE(host.objectName(), QStringLiteral("r9D01GptMbPanel"));
    QCOMPARE(ec->totalIoCount(), 0u);
    QCOMPARE(ecSmb->totalIoCount(), 0u);

    // 1. Probe VRM1 (0x42)
    QCOMPARE(host.probeVrm1(), R8BusProbeStatus::Hit);
    QCOMPARE(host.lastProbeStatus(), R8BusProbeStatus::Hit);
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("HIT")));

    // 2. Live refresh
    QVERIFY(host.refresh());
    QCOMPARE(host.innerPanel()->findChild<QLabel *>(QStringLiteral("label_8"))->text(), QStringLiteral("1200"));
    QCOMPARE(host.innerPanel()->findChild<QLabel *>(QStringLiteral("label_17"))->text(), QStringLiteral("1800"));

    // 3. Confirmation hook rejection -> ZERO writes
    host.setConfirmHook([](const QString &, const QString &) { return false; });
    const unsigned writesBeforeCancel = ecSmb->writeCount.load();
    host.innerPanel()->findChild<QLineEdit *>(QStringLiteral("lineEdit"))->setText(QStringLiteral("1350"));
    host.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton"))->click();
    QCOMPARE(ecSmb->writeCount.load(), writesBeforeCancel);

    // 4. Confirmation hook acceptance -> writes apply and read back cleanly
    host.setConfirmHook([](const QString &, const QString &) { return true; });
    host.innerPanel()->findChild<QLineEdit *>(QStringLiteral("lineEdit"))->setText(QStringLiteral("1350"));
    host.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton"))->click();
    QCOMPARE(host.innerPanel()->findChild<QLabel *>(QStringLiteral("label_8"))->text(), QStringLiteral("1350"));
    QCOMPARE(ec->stopCount.load(), ec->startCount.load());

    // 5. Export JSON + offline capture JSON load (ZERO hardware I/O)
    const QString exported = host.exportJson();
    const QJsonDocument doc = QJsonDocument::fromJson(exported.toUtf8());
    QVERIFY(doc.isObject());
    QCOMPARE(doc.object().value(QStringLiteral("feature_id")).toString(), QStringLiteral("r9.d01.gpt_mb"));

    const unsigned ioBeforeOffline = ec->totalIoCount() + ecSmb->totalIoCount();
    const QString rawCapture = QStringLiteral(
        "{\"board\":\"gpt\",\"action\":\"gpt-mb-refresh\",\"inputs\":{"
        "\"strix_halo\":true,"
        "\"vrm2825\":{\"p0_5f\":512,\"p0_21\":280,\"p0_24\":90,\"p0_2b\":110},"
        "\"ec_0x28\":{\"cmd_01\":133,\"cmd_02\":130,\"cmd_03\":2}"
        "}}");
    QVERIFY(host.loadOfflineCaptureJsonText(rawCapture));
    QCOMPARE(ec->totalIoCount() + ecSmb->totalIoCount(), ioBeforeOffline);
    QCOMPARE(host.innerPanel()->findChild<QLabel *>(QStringLiteral("label_8"))->text(), QStringLiteral("1400"));
    QCOMPARE(host.innerPanel()->findChild<QLabel *>(QStringLiteral("label_17"))->text(), QStringLiteral("1850"));
    QCOMPARE(host.innerPanel()->findChild<QLabel *>(QStringLiteral("label_50"))->text(), QStringLiteral("-20"));

    // Invalid JSON rejected cleanly
    QVERIFY(!host.loadOfflineCaptureJsonText(QStringLiteral("{bad json")));

    // File export/import round-trip
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString jsonFile = tmpDir.filePath(QStringLiteral("gpt_mb.json"));
    QVERIFY(host.exportJsonToFile(jsonFile));
    QVERIFY(host.loadOfflineCaptureJsonFile(jsonFile));
}

void R9D01GuiTest::testNvlMb3I2cAndEcSmbHostsLiveVroMmioAndOffline() {
    auto clk = std::make_shared<VirtualTestClock>();
    auto bus = std::make_shared<CountingLowLevelBus>(clk);
    auto ec = std::make_shared<D01MockEc>();
    auto nvlI2c = std::make_shared<D01MockSmbus>();
    auto mbSmb = std::make_shared<D01MockSmbus>();
    auto ecSmb = std::make_shared<D01MockSmbus>();
    seedNvlBus(*nvlI2c, *mbSmb);
    seedNvlBus(*ecSmb, *ecSmb);

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.clock = clk;
    ctx.transports.lowLevel = bus;
    ctx.transports.ec = ec;
    ctx.transports.nvlI2c = nvlI2c;
    ctx.transports.mbSmb = mbSmb;
    ctx.transports.ecSmbus = ecSmb;

    R9D01NvlMb3I2cHost host3(ctx);
    R9D01NvlMb3EcSmbHost host0(ctx);

    QCOMPARE(host3.objectName(), QStringLiteral("r9D01NvlMb3I2cPanel"));
    QCOMPARE(host0.objectName(), QStringLiteral("r9D01NvlMb3EcSmbPanel"));
    QVERIFY(!host3.isVrmInitialized());
    QVERIFY(!host0.isVrmInitialized());
    QCOMPARE(ec->totalIoCount(), 0u);
    QCOMPARE(nvlI2c->totalIoCount(), 0u);
    QCOMPARE(mbSmb->totalIoCount(), 0u);
    QCOMPARE(ecSmb->totalIoCount(), 0u);

    // Deferred initializeVrm() runs ONCE on first live refresh (still 0 ctor I/O!)
    QVERIFY(host3.refresh());
    QVERIFY(host0.refresh());
    QVERIFY(host3.isVrmInitialized());
    QVERIFY(host0.isVrmInitialized());
    QCOMPARE(ecSmb->vrm0xEfInitWrites.load(), 1u);
    QVERIFY(host0.refresh());
    QCOMPARE(ecSmb->vrm0xEfInitWrites.load(), 1u); // Must not re-run init on subsequent refreshes!
    QCOMPARE(host3.innerPanel()->findChild<QLabel *>(QStringLiteral("label_8"))->text(), QStringLiteral("1300"));
    QCOMPARE(host3.innerPanel()->findChild<QLabel *>(QStringLiteral("label_14"))->text(), QStringLiteral("820"));
    QCOMPARE(host0.innerPanel()->findChild<QLabel *>(QStringLiteral("label_8"))->text(), QStringLiteral("1300"));

    // Inner pushButton_3 / pushButton_4 MUST honor suppressDialogs_ (no modal QFileDialog hang!)
    host3.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton_3"))->click();
    QVERIFY(host3.statusBanner()->text().contains(QStringLiteral("suppressed")));
    host3.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton_4"))->click();
    QVERIFY(host3.statusBanner()->text().contains(QStringLiteral("suppressed")));
    host0.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton_3"))->click();
    QVERIFY(host0.statusBanner()->text().contains(QStringLiteral("suppressed")));
    host0.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton_4"))->click();
    QVERIFY(host0.statusBanner()->text().contains(QStringLiteral("suppressed")));

    // Confirm gate blocks live writes when hook returns false
    host3.setConfirmHook([](const QString &, const QString &) { return false; });
    const unsigned nvlWritesBefore = nvlI2c->writeCount.load();
    host3.innerPanel()->findChild<QLineEdit *>(QStringLiteral("lineEdit_16"))->setText(QStringLiteral("1120"));
    host3.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton"))->click();
    QCOMPARE(nvlI2c->writeCount.load(), nvlWritesBefore);

    // Confirm gate allows live GT write when hook returns true (loop 1, Vcore loop 0 preserved!)
    host3.setConfirmHook([](const QString &, const QString &) { return true; });
    host3.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton"))->click();
    QCOMPARE(host3.innerPanel()->findChild<QLabel *>(QStringLiteral("label_8"))->text(), QStringLiteral("1300"));
    QCOMPARE(host3.innerPanel()->findChild<QLabel *>(QStringLiteral("label_34"))->text(), QStringLiteral("1120"));

    // .vro save + load round-trip (both mode 3 and mode 0)
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString vro3 = tmpDir.filePath(QStringLiteral("nvl_mode3.vro"));
    const QString vro0 = tmpDir.filePath(QStringLiteral("nvl_mode0.vro"));
    QVERIFY(host3.saveVroToFile(vro3));
    QVERIFY(host3.loadVroFromFile(vro3));
    host0.setConfirmHook([](const QString &, const QString &) { return true; });
    QVERIFY(host0.saveVroToFile(vro0));
    QVERIFY(host0.loadVroFromFile(vro0));

    // Offline capture JSON load (ZERO hardware I/O)
    const unsigned ioBeforeOffline = nvlI2c->totalIoCount() + mbSmb->totalIoCount() + ecSmb->totalIoCount();
    const QString nvlCap = QStringLiteral(
        "{\"board\":\"nvl\",\"action\":\"nvl-mb3-refresh\",\"inputs\":{"
        "\"mode\":3,"
        "\"vrm3701\":{\"p0_cf\":2048,\"p0_21\":231,\"p1_cf\":2048,\"p1_21\":171,\"p2_cf\":2048,\"p2_21\":191},"
        "\"aux\":{\"0x20_1\":135,\"0x20_2\":133}"
        "}}");
    QVERIFY(host3.loadOfflineCaptureJsonText(nvlCap));
    QVERIFY(host0.loadOfflineCaptureJsonText(host3.exportJson()));
    QCOMPARE(nvlI2c->totalIoCount() + mbSmb->totalIoCount() + ecSmb->totalIoCount(), ioBeforeOffline);
    QCOMPARE(host3.innerPanel()->findChild<QLabel *>(QStringLiteral("label_8"))->text(), QStringLiteral("1400"));
    QCOMPARE(host0.innerPanel()->findChild<QLabel *>(QStringLiteral("label_8"))->text(), QStringLiteral("1400"));

    // NVL I2C MMIO base reconfiguration resets deferred VRM init flag cleanly
    host3.mmioBaseEdit()->setText(QStringLiteral("not_a_hex_addr"));
    QVERIFY(!host3.applyMmioBaseFromInput());
    host3.mmioBaseEdit()->setText(QStringLiteral("0x00000200003a0000"));
    QVERIFY(host3.applyMmioBaseFromInput());
    QVERIFY(!host3.isVrmInitialized());
    QCOMPARE(host3.nvlI2cMmioBase(), static_cast<std::uint64_t>(0x00000200003a0000ULL));
    QVERIFY(host3.exportJson().contains(QStringLiteral("0x00000200003a0000")));
}

void R9D01GuiTest::testMountCompassHostReadOnlyPollSpecAndOffline() {
    auto ec = std::make_shared<D01MockEc>();
    const std::array<std::uint8_t, 8> vals{{10u, 22u, 35u, 48u, 61u, 74u, 88u, 96u}};
    for (std::size_t i = 0; i < 8u; ++i) {
        ec->setByte(2u, static_cast<std::uint8_t>(0x0bu + i), vals[i]);
    }

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.ec = ec;

    R9D01MountCompassHost host(ctx);
    QCOMPARE(host.objectName(), QStringLiteral("r9D01MountCompassPanel"));
    QVERIFY(!host.isLiveMonitoring());
    QCOMPARE(ec->totalIoCount(), 0u);

    // Single-shot live poll -> updates all 8 zones and leaves zero timers running
    QCOMPARE(host.pollOnce(), 0);
    for (int i = 0; i < 8; ++i) {
        QCOMPARE(host.innerPanel()->valueLabel(i)->text(),
                 QString::number(vals[static_cast<std::size_t>(i)]));
    }
    const QList<QTimer *> timers = host.innerPanel()->findChildren<QTimer *>();
    for (int t = 0; t < timers.size(); ++t) {
        QVERIFY(!timers.at(t)->isActive());
    }

    // Spec parity
    host.showSpec();
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("Inner_NW")));
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("Read-Only")));

    // Offline capture JSON load (ZERO EC I/O)
    const unsigned ecIoBefore = ec->totalIoCount();
    const QString cap = QStringLiteral(
        "{\"board\":\"global\",\"action\":\"nvl-pressure-chart\","
        "\"inputs\":{\"ec_bank2_0x0b_0x12\":[5,15,25,35,45,55,65,75]}}");
    QVERIFY(host.loadOfflineCaptureJsonText(cap));
    QCOMPARE(ec->totalIoCount(), ecIoBefore);
    QCOMPARE(host.innerPanel()->valueLabel(0)->text(), QStringLiteral("5"));
    QCOMPARE(host.innerPanel()->valueLabel(7)->text(), QStringLiteral("75"));

    const QJsonDocument doc = QJsonDocument::fromJson(host.exportJson().toUtf8());
    QVERIFY(doc.isObject());
    QCOMPARE(doc.object().value(QStringLiteral("safety")).toString(), QStringLiteral("read_only"));
    QCOMPARE(doc.object().value(QStringLiteral("zones")).toArray().size(), 8);
}

void R9D01GuiTest::testForceSensorHostPollSpecLedAndOffline() {
    auto ec = std::make_shared<D01MockEc>();
    ec->setByte(3u, 0x00u, 0x00u); ec->setByte(3u, 0x01u, 0x00u);
    ec->setByte(3u, 0x02u, 0x03u); ec->setByte(3u, 0x03u, 0x64u);
    ec->setByte(3u, 0x0cu, 0x03u); ec->setByte(3u, 0x0du, 0xa2u);
    ec->setByte(3u, 0x26u, 0x04u); ec->setByte(3u, 0x27u, 0x00u);
    ec->setByte(1u, 0xa0u, 1u);

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.ec = ec;

    R9D01ForceSensorHost host(ctx);
    QCOMPARE(host.objectName(), QStringLiteral("r9D01ForceSensorPanel"));
    QCOMPARE(ec->totalIoCount(), 0u);

    // Poll + led-get + BUG-12 warmthColor parity
    const auto pollRes = host.pollOnce();
    QCOMPARE(pollRes.error, 0);
    QCOMPARE(pollRes.zones.size(), static_cast<std::size_t>(4u));
    const R8RgbColor base37 = r8PressureWarmthBaseColor(37, true);
    QCOMPARE(base37.r, static_cast<std::uint8_t>(57u));
    QCOMPARE(base37.g, static_cast<std::uint8_t>(163u));
    QCOMPARE(base37.b, static_cast<std::uint8_t>(230u));
    const R8ForceSensorRgb lightBlue = r8ForceSensorWarmthColor(R8ForceSensorProtocol::Nvl8ZoneEcPage2, 0);
    QCOMPARE(lightBlue.r, static_cast<std::uint8_t>(20u));
    QCOMPARE(lightBlue.g, static_cast<std::uint8_t>(20u));
    QCOMPARE(lightBlue.b, static_cast<std::uint8_t>(255u));
    int ledMode = -1;
    QCOMPARE(host.readLedMode(ledMode), 0);
    QCOMPARE(ledMode, 1);

    // led-set confirmation gate: cancel issues ZERO writes
    host.setConfirmHook([](const QString &, const QString &) { return false; });
    const unsigned writesBefore = ec->writeCount.load();
    QCOMPARE(host.setLedMode(2), -ECANCELED);
    QCOMPARE(ec->writeCount.load(), writesBefore);
    QCOMPARE(ec->getByte(1u, 0xa0u), static_cast<std::uint8_t>(1u));

    // led-set confirmation gate: accept writes EC[1, 0xA0]
    host.setConfirmHook([](const QString &, const QString &) { return true; });
    QCOMPARE(host.setLedMode(2), 0);
    QCOMPARE(ec->getByte(1u, 0xa0u), static_cast<std::uint8_t>(2u));

    // Spec + offline JSON load (ZERO EC I/O)
    host.showSpec();
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("PressureChartWidget")));

    const unsigned ecIoBefore = ec->totalIoCount();
    const QString cap = QStringLiteral(
        "{\"board\":\"global\",\"action\":\"old-pressure-chart\","
        "\"inputs\":{\"ec_bank3_raw16\":[0,868,930,1024],\"led_mode\":3}}");
    QVERIFY(host.loadOfflineCaptureJsonText(cap));
    QCOMPARE(ec->totalIoCount(), ecIoBefore);
    QCOMPARE(host.innerPanel()->ledModeCombo()->currentIndex(), 3);
    QVERIFY(host.exportJson().contains(QStringLiteral("r9.d01.force_sensor_4zone")));
}

void R9D01GuiTest::testDramRgbHostProbeApplyDarkConfirmAndOffline() {
    auto clk = std::make_shared<VirtualTestClock>();
    auto mbSmb = std::make_shared<D01MockSmbus>();
    mbSmb->defaultProbeHit = false;
    mbSmb->probes[0xa0u] = R8BusProbeStatus::Hit;
    mbSmb->auraDevices[0xe0u] = true;

    auto ecSmb = std::make_shared<D01MockSmbus>();
    ecSmb->defaultProbeHit = false;
    ecSmb->probes[0xa2u] = R8BusProbeStatus::Hit;
    ecSmb->auraDevices[0xe2u] = true;

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.clock = clk;
    ctx.transports.mbSmb = mbSmb;
    ctx.transports.ecSmbus = ecSmb;

    R9D01DramRgbHost host(ctx);
    QCOMPARE(host.objectName(), QStringLiteral("r9D01DramRgbPanel"));
    QCOMPARE(host.selectedBusName(), QStringLiteral("auto"));
    QVERIFY(host.hasSelectedBusTransport());
    QCOMPARE(mbSmb->totalIoCount(), 0u);
    QCOMPARE(ecSmb->totalIoCount(), 0u);

    // Probe exercises R9D01DramRgbBusAdapter Send-Byte fallback (D01MockSmbus::writeBlock rejects dataLen==0!)
    const auto pr = host.probe();
    QCOMPARE(pr.error, 0);
    QCOMPARE(pr.dimmSlots.size(), static_cast<std::size_t>(1u));
    QVERIFY(mbSmb->sendByte0x81Writes.load() >= 1u);

    // Reject confirmation -> ZERO SMBus writes on both Apply button and Dark!
    host.setConfirmHook([](const QString &, const QString &) { return false; });
    const unsigned writesBefore = mbSmb->writeCount.load();
    host.innerPanel()->modeCombo()->setCurrentIndex(1); // Static
    host.innerPanel()->redSlider()->setValue(0x11);
    host.innerPanel()->greenSlider()->setValue(0x22);
    host.innerPanel()->blueSlider()->setValue(0x33);
    host.innerPanel()->applyButton()->click();
    QCOMPARE(mbSmb->writeCount.load(), writesBefore);
    QVERIFY(!host.applyDarkAll());
    QCOMPARE(mbSmb->writeCount.load(), writesBefore);

    // Accept confirmation -> Static applies exact (R, B, G) + Send-Byte preamble fallback
    host.setConfirmHook([](const QString &, const QString &) { return true; });
    mbSmb->rgbDataWrites.clear();
    QVERIFY(host.applyCurrentSelection());
    QCOMPARE(host.lastApplyError(), 0);
    QVERIFY(mbSmb->sendByte0x80Writes.load() >= 1u);
    QVERIFY(mbSmb->rgbDataWrites.size() >= 24u);
    const std::size_t base = mbSmb->rgbDataWrites.size() - 24u;
    QCOMPARE(mbSmb->rgbDataWrites[base + 0], static_cast<std::uint8_t>(0x11u));
    QCOMPARE(mbSmb->rgbDataWrites[base + 1], static_cast<std::uint8_t>(0x33u));
    QCOMPARE(mbSmb->rgbDataWrites[base + 2], static_cast<std::uint8_t>(0x22u));

    // Negative SMBus write failure MUST NOT mask as success on applyCurrentSelection() or applyDarkAll()!
    mbSmb->failWriteAddr = 0xe0;
    mbSmb->failWriteErr = -EIO;
    QVERIFY(!host.applyCurrentSelection());
    QCOMPARE(host.lastApplyError(), -EIO);
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("failed")));
    QVERIFY(!host.applyDarkAll());
    QCOMPARE(host.lastApplyError(), -EIO);
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("failed")));
    mbSmb->failWriteAddr = -1;

    // Recovery: Dark turns off cleanly with lastApplyError == 0 + BUG-11 double 24-zero flush
    mbSmb->rgbDataWrites.clear();
    QVERIFY(host.applyDarkAll());
    QCOMPARE(host.lastApplyError(), 0);
    QCOMPARE(mbSmb->rgbDataWrites.size(), static_cast<std::size_t>(64u)); // 24 zero + 16 enable + 24 zero
    for (std::size_t i = 40u; i < 64u; ++i) {
        QCOMPARE(mbSmb->rgbDataWrites[i], static_cast<std::uint8_t>(0x00u));
    }
    QCOMPARE(host.innerPanel()->modeCombo()->currentIndex(), 0);
    QVERIFY(!host.innerPanel()->controller().animationActive());

    // Bus selector parity (auto|amd-fch-smb|mbsmb|ecsmb|nvl-i2c|i2c)
    QVERIFY(!host.selectBus(QStringLiteral("bad-bus")));
    QVERIFY(host.selectBus(QStringLiteral("mbsmb")));
    QCOMPARE(host.selectedBusName(), QStringLiteral("mbsmb"));
    QVERIFY(host.selectBus(QStringLiteral("ecsmb")));
    QCOMPARE(host.selectedBusName(), QStringLiteral("ecsmb"));
    const auto ecPr = host.probe();
    QCOMPARE(ecPr.error, 0);
    QCOMPARE(ecPr.dimmSlots.size(), static_cast<std::size_t>(1u));
    QCOMPARE(ecPr.dimmSlots[0].rgbAddr, static_cast<std::uint8_t>(0xe2u));
    QVERIFY(ecSmb->sendByte0x81Writes.load() >= 1u);
    QVERIFY(host.exportJson().contains(QStringLiteral("\"bus\": \"ecsmb\"")));

    QVERIFY(host.selectBus(QStringLiteral("amd-fch-smb")));
    QCOMPARE(host.selectedBusName(), QStringLiteral("amd-fch-smb"));
    QVERIFY(!host.hasSelectedBusTransport()); // no lowLevel or amdFchSmb bound
    QCOMPARE(host.probe().error, -ENODEV);

    QVERIFY(host.selectBus(QStringLiteral("i2c")));
    QVERIFY(!host.hasSelectedBusTransport());
    QVERIFY(!host.applyCurrentSelection());
    QCOMPARE(host.lastApplyError(), -ENODEV);

    // AM5 auto-routing & explicit AMD FCH-SMB parity (zero ctor I/O, zero Intel mbSmb touches!)
    {
        class Am5DramRgbBus final : public R8LowLevelBus {
        public:
            explicit Am5DramRgbBus(std::shared_ptr<R8Clock> c) : clock_(std::move(c)) {}
            std::atomic<unsigned> opCount{0};
            std::atomic<unsigned> intelMbSmbOps{0};
            std::atomic<unsigned> amdFchOps{0};
            std::atomic<unsigned> sendByte81Count{0};
            std::uint8_t sts = 0;
            std::uint8_t cmd = 0;
            std::uint8_t slva = 0;
            std::uint8_t d0 = 0;

            int checkpoint() const override { return 0; }
            int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
                ++opCount;
                out = 0;
                if (port >= 0xefa0u && port <= 0xefafu) ++intelMbSmbOps;
                if (port >= 0x0b00u && port <= 0x0b0fu) {
                    ++amdFchOps;
                    const std::uint8_t reg = static_cast<std::uint8_t>(port - 0x0b00u);
                    if (reg == 0x00u) out = sts;
                    else if (reg == 0x05u) out = d0;
                }
                return 0;
            }
            int ioWrite(std::uint16_t port, int, std::uint32_t val) override {
                ++opCount;
                if (port >= 0xefa0u && port <= 0xefafu) ++intelMbSmbOps;
                if (port >= 0x0b00u && port <= 0x0b0fu) {
                    ++amdFchOps;
                    const std::uint8_t reg = static_cast<std::uint8_t>(port - 0x0b00u);
                    const std::uint8_t b = static_cast<std::uint8_t>(val & 0xffu);
                    if (reg == 0x00u) sts = static_cast<std::uint8_t>(sts & ~b);
                    else if (reg == 0x03u) cmd = b;
                    else if (reg == 0x04u) slva = b;
                    else if (reg == 0x05u) d0 = b;
                    else if (reg == 0x02u && (b & 0x40u) != 0u) {
                        const std::uint8_t a = static_cast<std::uint8_t>(slva & 0xfeu);
                        const std::uint8_t proto = static_cast<std::uint8_t>(b & 0x1cu);
                        if (a == 0xa2u || a == 0xe2u) {
                            if (proto == 0x04u && cmd == 0x81u) ++sendByte81Count;
                            d0 = 0x5au;
                            sts = 0x02u;
                        } else {
                            sts = 0x04u;
                        }
                    }
                }
                return 0;
            }
            int ecRead(std::uint8_t, std::uint8_t &out) override { ++opCount; out = 0; return 0; }
            int ecWrite(std::uint8_t, std::uint8_t) override { ++opCount; return 0; }
            int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
                ++opCount;
                out = (phys == R8AmdFchSmbConfig::DefaultPmioBase) ? 0x0b00u : 0u;
                return 0;
            }
            int memWrite(std::uint64_t, int, std::uint64_t) override { ++opCount; return 0; }
            int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
                ++opCount;
                if (b == 0u && d == 0u && f == 0u && off == 0x00u) out = 0x14d81022u;
                else if (b == 0u && d == 0x14u && f == 0u && off == 0x00u) out = 0x790b1022u;
                else out = 0xffffffffu;
                return 0;
            }
            int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override { ++opCount; return 0; }
            int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { ++opCount; out = 0; return 0; }
            int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { ++opCount; return 0; }
            CpuIdReply cpuid(unsigned, std::uint32_t, std::uint32_t) override { ++opCount; return CpuIdReply(); }
            R8Clock &clock() override { return *clock_; }
        private:
            std::shared_ptr<R8Clock> clock_;
        };

        auto am5Bus = std::make_shared<Am5DramRgbBus>(clk);
        R9PanelLiveContext am5Ctx;
        am5Ctx.suppressDialogs = true;
        am5Ctx.transports = makeR9LiveTransportBundleFromBus(am5Bus, R9LiveTransportConfig(), clk);

        R9D01DramRgbHost am5Host(am5Ctx);
        QCOMPARE(am5Host.selectedBusName(), QStringLiteral("auto"));
        QCOMPARE(am5Bus->opCount.load(), 0u); // ZERO ctor I/O!

        const auto am5Pr = am5Host.probe();
        QCOMPARE(am5Pr.error, 0);
        QCOMPARE(am5Pr.dimmSlots.size(), static_cast<std::size_t>(1u));
        QCOMPARE(am5Pr.dimmSlots[0].rgbAddr, static_cast<std::uint8_t>(0xe2u));
        QCOMPARE(am5Bus->intelMbSmbOps.load(), 0u); // ZERO 0xefa0 touches on AM5!
        QVERIFY(am5Bus->amdFchOps.load() > 0u);
        QVERIFY(am5Bus->sendByte81Count.load() >= 1u);
        QVERIFY(am5Host.statusBanner()->text().contains(QStringLiteral("amd-fch-smb")));
    }

    // Offline JSON load (ZERO SMBus I/O)
    const unsigned smbIoBefore = mbSmb->totalIoCount() + ecSmb->totalIoCount();
    const QString cap = QStringLiteral(
        "{\"aura_addrs\":[224,226],\"mode\":\"static\",\"color\":{\"r\":10,\"g\":20,\"b\":30}}");
    QVERIFY(host.loadOfflineCaptureJsonText(cap));
    QCOMPARE(mbSmb->totalIoCount() + ecSmb->totalIoCount(), smbIoBefore);
    QCOMPARE(host.innerPanel()->redSlider()->value(), 10);
    QCOMPARE(host.innerPanel()->greenSlider()->value(), 20);
    QCOMPARE(host.innerPanel()->blueSlider()->value(), 30);
    QVERIFY(host.exportJson().contains(QStringLiteral("r9.d01.dram_rgb")));
}

void R9D01GuiTest::testAm5TunersHostRefreshMetaApplyAndOffline() {
    auto clk = std::make_shared<VirtualTestClock>();
    auto ec = std::make_shared<D01MockEc>();
    ec->setByte(2u, 0x5cu, 0x02u);
    ec->setByte(2u, 0x5du, 0x08u);
    ec->setRegByte(0u, 0x28u, 0x01u, 0x8au); // +10

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.clock = clk;
    ctx.transports.ec = ec;

    R9D01Am5TunersHost host(ctx);
    QCOMPARE(host.objectName(), QStringLiteral("r9D01Am5TunersPanel"));
    QCOMPARE(ec->totalIoCount(), 0u);

    // Refresh
    QCOMPARE(host.refresh().error, 0);
    QCOMPARE(host.innerPanel()->fieldLineEdit(0)->text(), QStringLiteral("10"));

    // Metadata parity
    host.showMetadata();
    QVERIFY(host.statusBanner()->text().contains(QStringLiteral("11")));

    // Confirm gate cancel -> ZERO writes
    host.setConfirmHook([](const QString &, const QString &) { return false; });
    const unsigned writesBefore = ec->writeCount.load();
    host.innerPanel()->fieldLineEdit(0)->setText(QStringLiteral("12"));
    host.innerPanel()->fieldLineEdit(8)->setText(QStringLiteral("-9"));
    host.innerPanel()->flagCheckBox(1)->setChecked(true);
    host.innerPanel()->flagCheckBox(10)->setChecked(true);
    host.innerPanel()->applyButton()->click();
    QCOMPARE(ec->writeCount.load(), writesBefore);

    // Confirm gate accept -> writes commit cleanly
    host.setConfirmHook([](const QString &, const QString &) { return true; });
    host.innerPanel()->applyButton()->click();
    QCOMPARE(host.innerPanel()->lastError(), 0);
    QCOMPARE(ec->getByte(2u, 0x58u), static_cast<std::uint8_t>(0xfeu));
    QCOMPARE(ec->getByte(2u, 0x59u), static_cast<std::uint8_t>(0x18u));

    // Offline JSON load (ZERO EC I/O)
    const unsigned ecIoBefore = ec->totalIoCount();
    const QString cap = QStringLiteral(
        "{\"inputs\":{\"raw_fields\":[133,5,0,0,0,0,0,0,137,0,0],\"ec2_5c\":2,\"ec2_5d\":0}}");
    QVERIFY(host.loadOfflineCaptureJsonText(cap));
    QCOMPARE(ec->totalIoCount(), ecIoBefore);
    QCOMPARE(host.innerPanel()->fieldLineEdit(0)->text(), QStringLiteral("5"));
    QCOMPARE(host.innerPanel()->fieldLineEdit(1)->text(), QStringLiteral("-5"));
    QCOMPARE(host.innerPanel()->fieldLineEdit(8)->text(), QStringLiteral("9"));
    QVERIFY(host.innerPanel()->flagCheckBox(10)->isChecked()); // inverted 0x5D bit 4 == 0 -> checked!
    QVERIFY(host.exportJson().contains(QStringLiteral("r9.d01.am5_tuners")));
}

void R9D01GuiTest::testTr5Vrm0AndVrm1HostsInitRefreshApplyAndOffline() {
    auto clk = std::make_shared<VirtualTestClock>();
    auto ec = std::make_shared<D01MockEc>();

    ec->setRegByte(0u, 0x84u, 0x20u, 0x17u); // exp -9
    ec->setRegByte(0u, 0x90u, 0x20u, 0x16u); // exp -10

    ec->setRegWord(0u, 0x84u, 0x2bu, r8Vrm192cEncodeLinear16Mv(800, -9));
    ec->setRegWord(0u, 0x84u, 0x24u, r8Vrm192cEncodeLinear16Mv(1450, -9));
    ec->setRegWord(0u, 0x84u, 0x33u, r8Vrm192cEncodeFrequencyKhz(600));
    ec->setMfrSub(0u, 0x84u, 0x07u, r8Vrm192cEncodeGamerLl(2.5));
    ec->setMfrSub(0u, 0x84u, 0x01u, 1u);
    ec->setMfrSub(0u, 0x84u, 0x02u, 1u);
    ec->setMfrSub(0u, 0x84u, 0x05u, 0xa6u);

    ec->setRegWord(0u, 0x90u, 0x2bu, r8Vrm192cEncodeLinear16Mv(750, -10));
    ec->setRegWord(0u, 0x90u, 0x24u, r8Vrm192cEncodeLinear16Mv(1400, -10));
    ec->setRegWord(0u, 0x90u, 0x33u, r8Vrm192cEncodeFrequencyKhz(500));

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.clock = clk;
    ctx.transports.ec = ec;

    R9D01Tr5Vrm0Host vrm0(ctx);
    R9D01Tr5Vrm1Host vrm1(ctx);
    QCOMPARE(vrm0.objectName(), QStringLiteral("r9D01Tr5Vrm0Panel"));
    QCOMPARE(vrm1.objectName(), QStringLiteral("r9D01Tr5Vrm1Panel"));
    QCOMPARE(ec->totalIoCount(), 0u);

    // Init & Calibrate both instances + BUG-10 trailing {0,0,0,0} MFR 0xCD release flush
    ec->cdWriteLog.clear();
    QCOMPARE(vrm0.initializeVrm().error, 0);
    QCOMPARE(ec->cdWriteLog.size(), static_cast<std::size_t>(16u));
    for (std::size_t i = 0; i < 8u; ++i) {
        QCOMPARE(ec->cdWriteLog[i * 2 + 1][0], static_cast<std::uint8_t>(0x00u));
        QCOMPARE(ec->cdWriteLog[i * 2 + 1][1], static_cast<std::uint8_t>(0x00u));
        QCOMPARE(ec->cdWriteLog[i * 2 + 1][2], static_cast<std::uint8_t>(0x00u));
        QCOMPARE(ec->cdWriteLog[i * 2 + 1][3], static_cast<std::uint8_t>(0x00u));
    }
    QCOMPARE(vrm0.innerPanel()->controller().voutExponent(), -9);
    QCOMPARE(vrm0.innerPanel()->vcoreFreqEdit()->text(), QStringLiteral("600"));
    QCOMPARE(vrm0.innerPanel()->vcoreSlewUpCombo()->currentIndex(), 6);
    QCOMPARE(vrm0.innerPanel()->vcoreSlewDownCombo()->currentIndex(), 10);

    QCOMPARE(vrm1.initializeVrm().error, 0);
    QCOMPARE(vrm1.innerPanel()->controller().voutExponent(), -10);
    QCOMPARE(vrm1.innerPanel()->vcoreFreqEdit()->text(), QStringLiteral("500"));

    // Confirm gate cancel -> ZERO writes
    vrm0.setConfirmHook([](const QString &, const QString &) { return false; });
    const unsigned writesBefore = ec->writeCount.load();
    vrm0.innerPanel()->vcoreFreqEdit()->setText(QStringLiteral("700"));
    vrm0.innerPanel()->vcoreApplyButton()->click();
    QCOMPARE(ec->writeCount.load(), writesBefore);

    // Confirm gate accept -> writes apply & verify readback
    vrm0.setConfirmHook([](const QString &, const QString &) { return true; });
    vrm0.innerPanel()->vcoreApplyButton()->click();
    QCOMPARE(vrm0.innerPanel()->lastError(), 0);
    QCOMPARE(vrm0.innerPanel()->vcoreFreqEdit()->text(), QStringLiteral("700"));
    QCOMPARE(ec->stopCount.load(), ec->startCount.load());

    // Offline JSON load + export round-trip (ZERO EC I/O)
    const unsigned ecIoBefore = ec->totalIoCount();
    const QString exported0 = vrm0.exportJson();
    QVERIFY(exported0.contains(QStringLiteral("r9.d01.tr5_vrm0")));
    QVERIFY(vrm1.loadOfflineCaptureJsonText(exported0));
    QCOMPARE(ec->totalIoCount(), ecIoBefore);
    QCOMPARE(vrm1.innerPanel()->vcoreFreqEdit()->text(), QStringLiteral("700"));
    QVERIFY(vrm1.exportJson().contains(QStringLiteral("r9.d01.tr5_vrm1")));
}

void R9D01GuiTest::testIntelOnlyAmdGuards() {
    class AmdGuardBus final : public R8LowLevelBus {
    public:
        explicit AmdGuardBus(std::shared_ptr<R8Clock> c) : clock_(std::move(c)) {}
        std::atomic<unsigned> hwOpCount{0};
        std::atomic<unsigned> cpuidCount{0};
        std::atomic<unsigned> intelMbSmbOps{0};
        std::atomic<unsigned> amdFchOps{0};
        std::uint8_t sts = 0;
        std::uint8_t cmd = 0;
        std::uint8_t slva = 0;
        std::uint8_t d0 = 0;

        int checkpoint() const override { return 0; }
        int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
            ++hwOpCount;
            out = 0;
            if (port >= 0xefa0u && port <= 0xefafu) ++intelMbSmbOps;
            if (port >= 0x0b00u && port <= 0x0b0fu) {
                ++amdFchOps;
                const std::uint8_t reg = static_cast<std::uint8_t>(port - 0x0b00u);
                if (reg == 0x00u) out = sts;
                else if (reg == 0x05u) out = d0;
            }
            return 0;
        }
        int ioWrite(std::uint16_t port, int, std::uint32_t val) override {
            ++hwOpCount;
            if (port >= 0xefa0u && port <= 0xefafu) ++intelMbSmbOps;
            if (port >= 0x0b00u && port <= 0x0b0fu) {
                ++amdFchOps;
                const std::uint8_t reg = static_cast<std::uint8_t>(port - 0x0b00u);
                const std::uint8_t b = static_cast<std::uint8_t>(val & 0xffu);
                if (reg == 0x00u) sts = static_cast<std::uint8_t>(sts & ~b);
                else if (reg == 0x03u) cmd = b;
                else if (reg == 0x04u) slva = b;
                else if (reg == 0x05u) d0 = b;
                else if (reg == 0x02u && (b & 0x40u) != 0u) {
                    const std::uint8_t a = static_cast<std::uint8_t>(slva & 0xfeu);
                    if (a == 0xa2u || a == 0xe2u) {
                        d0 = 0x5au;
                        sts = 0x02u;
                    } else {
                        sts = 0x04u;
                    }
                }
            }
            return 0;
        }
        int ecRead(std::uint8_t, std::uint8_t &out) override { ++hwOpCount; out = 0; return 0; }
        int ecWrite(std::uint8_t, std::uint8_t) override { ++hwOpCount; return 0; }
        int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
            ++hwOpCount;
            out = (phys == R8AmdFchSmbConfig::DefaultPmioBase) ? 0x0b00u : 0u;
            return 0;
        }
        int memWrite(std::uint64_t, int, std::uint64_t) override { ++hwOpCount; return 0; }
        int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
            ++hwOpCount;
            if (b == 0u && d == 0u && f == 0u && off == 0x00u) out = 0x14d81022u;
            else if (b == 0u && d == 0x14u && f == 0u && off == 0x00u) out = 0x790b1022u;
            else out = 0xffffffffu;
            return 0;
        }
        int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
            ++hwOpCount;
            return 0;
        }
        int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { ++hwOpCount; out = 0; return 0; }
        int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { ++hwOpCount; return 0; }
        CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
            ++cpuidCount;
            CpuIdReply r;
            r.error = 0;
            if (leaf == 0u) {
                r.words[0] = 0x10u;
                r.words[1] = 0x68747541u; // "Auth"
                r.words[3] = 0x69746e65u; // "enti"
                r.words[2] = 0x444d4163u; // "cAMD"
            }
            return r;
        }
        R8Clock &clock() override { return *clock_; }
    private:
        std::shared_ptr<R8Clock> clock_;
    };

    auto clk = std::make_shared<VirtualTestClock>();
    auto amdBus = std::make_shared<AmdGuardBus>(clk);
    auto ec = std::make_shared<D01MockEc>();
    auto nvlI2c = std::make_shared<D01MockSmbus>();
    auto mbSmb = std::make_shared<D01MockSmbus>();
    auto ecSmb = std::make_shared<D01MockSmbus>();
    seedNvlBus(*nvlI2c, *mbSmb);
    seedNvlBus(*ecSmb, *ecSmb);
    seedGptBus(*ecSmb);
    for (std::uint8_t off = 0x0bu; off <= 0x12u; ++off) ec->setByte(2u, off, 35u);
    ec->setByte(3u, 0x00u, 0x03u);
    ec->setByte(3u, 0x01u, 0x20u);

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.clock = clk;
    ctx.transports.lowLevel = amdBus;
    ctx.transports.ec = ec;
    ctx.transports.nvlI2c = nvlI2c;
    ctx.transports.mbSmb = mbSmb;
    ctx.transports.ecSmbus = ecSmb;

    R9D01NvlMb3I2cHost host3(ctx);
    R9D01NvlMb3EcSmbHost host0(ctx);
    R9D01GptMbHost gptHost(ctx);
    R9D01MountCompassHost mcHost(ctx);
    R9D01ForceSensorHost fsHost(ctx);

    // STRICT: ZERO ctor I/O (not even cpuid!) across all hosts
    QCOMPARE(amdBus->hwOpCount.load(), 0u);
    QCOMPARE(amdBus->cpuidCount.load(), 0u);
    QCOMPARE(ec->totalIoCount(), 0u);
    QCOMPARE(nvlI2c->totalIoCount(), 0u);
    QCOMPARE(mbSmb->totalIoCount(), 0u);
    QCOMPARE(ecSmb->totalIoCount(), 0u);

    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString vroFile = tmpDir.filePath(QStringLiteral("amd_blocked.vro"));
    {
        QFile f(vroFile);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("1200,\n1100,\n770,\n770,\n3,\n1250,\n1800,\n1800,\n1800,\n1800,\n1100,\n1800,\n850,\n1250,\n");
    }

    // 1. R9D01NvlMb3I2cHost: all live ops cleanly refused with -ENODEV and 0 HW/I2C/SMBus/EC ops
    QVERIFY(!host3.refresh());
    QVERIFY(!host3.isVrmInitialized());
    QVERIFY(host3.statusBanner()->text().contains(QStringLiteral("ENODEV")));
    QVERIFY(host3.statusBanner()->text().contains(QStringLiteral("AuthenticAMD")));
    QVERIFY(!host3.saveVroToFile(tmpDir.filePath(QStringLiteral("out3.vro"))));
    QVERIFY(!host3.loadVroFromFile(vroFile));

    // Write cancel stays 0-I/O (even 0 extra cpuid!); write accept refuses with -ENODEV and 0 writes
    const unsigned cpuidBeforeCancel3 = amdBus->cpuidCount.load();
    host3.setConfirmHook([](const QString &, const QString &) { return false; });
    host3.innerPanel()->findChild<QLineEdit *>(QStringLiteral("lineEdit"))->setText(QStringLiteral("1250"));
    host3.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton"))->click();
    QCOMPARE(amdBus->cpuidCount.load(), cpuidBeforeCancel3);

    host3.setConfirmHook([](const QString &, const QString &) { return true; });
    host3.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton"))->click();
    QVERIFY(host3.statusBanner()->text().contains(QStringLiteral("ENODEV")));

    // 2. R9D01NvlMb3EcSmbHost: all live ops cleanly refused with -ENODEV and 0 HW/EC-SMBus ops
    QVERIFY(!host0.refresh());
    QVERIFY(!host0.isVrmInitialized());
    QVERIFY(host0.statusBanner()->text().contains(QStringLiteral("ENODEV")));
    QVERIFY(host0.statusBanner()->text().contains(QStringLiteral("AuthenticAMD")));
    QVERIFY(!host0.saveVroToFile(tmpDir.filePath(QStringLiteral("out0.vro"))));
    QVERIFY(!host0.loadVroFromFile(vroFile));

    host0.setConfirmHook([](const QString &, const QString &) { return true; });
    host0.innerPanel()->findChild<QLineEdit *>(QStringLiteral("lineEdit"))->setText(QStringLiteral("1250"));
    host0.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton"))->click();
    QVERIFY(host0.statusBanner()->text().contains(QStringLiteral("ENODEV")));

    QCOMPARE(amdBus->hwOpCount.load(), 0u);
    QCOMPARE(ec->totalIoCount(), 0u);
    QCOMPARE(nvlI2c->totalIoCount(), 0u);
    QCOMPARE(mbSmb->totalIoCount(), 0u);
    QCOMPARE(ecSmb->totalIoCount(), 0u);

    // 3. R9D01DramRgbHost: explicit nvl-i2c refused (-ENODEV, 0 HW ops), while auto & amd-fch-smb work 100%!
    R9PanelLiveContext dramCtx;
    dramCtx.suppressDialogs = true;
    dramCtx.transports = makeR9LiveTransportBundleFromBus(amdBus, R9LiveTransportConfig(), clk);
    R9D01DramRgbHost dramHost(dramCtx);
    QCOMPARE(amdBus->hwOpCount.load(), 0u);

    QVERIFY(dramHost.selectBus(QStringLiteral("nvl-i2c")));
    QCOMPARE(amdBus->hwOpCount.load(), 0u);
    const auto nvlPr = dramHost.probe();
    QCOMPARE(nvlPr.error, -ENODEV);
    QCOMPARE(nvlPr.boundary, std::string("intel_only"));
    QVERIFY(dramHost.statusBanner()->text().contains(QStringLiteral("ENODEV")));
    QVERIFY(dramHost.statusBanner()->text().contains(QStringLiteral("AuthenticAMD")));
    QCOMPARE(amdBus->hwOpCount.load(), 0u);

    // Auto and explicit amd-fch-smb STILL succeed on the exact same AuthenticAMD host!
    QVERIFY(dramHost.selectBus(QStringLiteral("auto")));
    const auto amdPr = dramHost.probe();
    QCOMPARE(amdPr.error, 0);
    QCOMPARE(amdPr.dimmSlots.size(), static_cast<std::size_t>(1u));
    QCOMPARE(amdBus->intelMbSmbOps.load(), 0u);
    QVERIFY(amdBus->amdFchOps.load() > 0u);

    // Switching back to nvl-i2c after probing slots: apply & dark refuse cleanly with -ENODEV and 0 new HW ops!
    QVERIFY(dramHost.selectBus(QStringLiteral("nvl-i2c")));
    const unsigned hwBeforeNvlApply = amdBus->hwOpCount.load();
    dramHost.setConfirmHook([](const QString &, const QString &) { return false; });
    QVERIFY(!dramHost.applyCurrentSelection());
    QCOMPARE(dramHost.lastApplyError(), -ECANCELED);
    QCOMPARE(amdBus->hwOpCount.load(), hwBeforeNvlApply);

    dramHost.setConfirmHook([](const QString &, const QString &) { return true; });
    QVERIFY(!dramHost.applyCurrentSelection());
    QCOMPARE(dramHost.lastApplyError(), -ENODEV);
    QVERIFY(!dramHost.applyDarkAll());
    QCOMPARE(dramHost.lastApplyError(), -ENODEV);
    QCOMPARE(amdBus->hwOpCount.load(), hwBeforeNvlApply);

    // 4. AMD-valid D01 panels (Mount Compass, Force Sensor, GPT MB) still succeed on AuthenticAMD!
    QCOMPARE(mcHost.pollOnce(), 0);
    QCOMPARE(fsHost.pollOnce().error, 0);
    QVERIFY(gptHost.refresh());
}

void R9D01GuiTest::testMountCompassAndForceSensorSentinelsAndDmiGate() {
    // 1. Mount Compass: DMI gate ("Pro WS W790-ACE" refused with 0 EC I/O, "ROG MAXIMUS Z990 APEX" allowed)
    //    + all-0xFF Bank-2 unpopulated sentinel -> onReadFailed(-ENODEV) while value 120 passes!
    {
        auto ec = std::make_shared<D01MockEc>();
        for (std::uint8_t i = 0; i < 8u; ++i) {
            ec->setByte(2u, static_cast<std::uint8_t>(0x0bu + i), static_cast<std::uint8_t>(15u + i * 15u));
        }

        R9PanelLiveContext w790Ctx;
        w790Ctx.suppressDialogs = true;
        w790Ctx.transports.ec = ec;
        w790Ctx.transports.dmiBoardName = "Pro WS W790-ACE";

        R9D01MountCompassHost w790Host(w790Ctx);
        QCOMPARE(ec->totalIoCount(), 0u); // ZERO ctor I/O!
        QCOMPARE(w790Host.pollOnce(), -ENODEV);
        QCOMPARE(ec->totalIoCount(), 0u); // ZERO EC I/O on unsupported board!
        QVERIFY(w790Host.statusBanner()->text().contains(QStringLiteral("ENODEV")));
        QVERIFY(w790Host.statusBanner()->text().contains(QStringLiteral("Pro WS W790-ACE")));

        w790Host.startLiveMonitoring();
        QVERIFY(!w790Host.isLiveMonitoring());
        QCOMPARE(ec->totalIoCount(), 0u);
        QVERIFY(w790Host.statusBanner()->text().contains(QStringLiteral("ENODEV")));

        // Supported Z990 APEX board succeeds (incl. value 120!), then rejects all-0xFF sentinel!
        R9PanelLiveContext z990Ctx;
        z990Ctx.suppressDialogs = true;
        z990Ctx.transports.ec = ec;
        z990Ctx.transports.dmiBoardName = "ROG MAXIMUS Z990 APEX";

        R9D01MountCompassHost z990Host(z990Ctx);
        QCOMPARE(ec->totalIoCount(), 0u);
        QCOMPARE(z990Host.pollOnce(), 0);
        QCOMPARE(z990Host.innerPanel()->valueLabel(7)->text(), QStringLiteral("120"));

        for (std::uint8_t i = 0; i < 8u; ++i) {
            ec->setByte(2u, static_cast<std::uint8_t>(0x0bu + i), 0xFFu);
        }
        QCOMPARE(z990Host.pollOnce(), -ENODEV);
        QVERIFY(z990Host.innerPanel()->frame().stale);
        QCOMPARE(z990Host.innerPanel()->frame().lastError, -ENODEV);
        QVERIFY(!z990Host.innerPanel()->frame().valid[0]);
        QVERIFY(z990Host.statusBanner()->text().contains(QStringLiteral("ENODEV")));

        // 7x 0xFF + 1x 120 MUST pass!
        ec->setByte(2u, 0x12u, 120u);
        QCOMPARE(z990Host.pollOnce(), 0);
        QVERIFY(!z990Host.innerPanel()->frame().stale);
        QCOMPARE(z990Host.innerPanel()->valueLabel(7)->text(), QStringLiteral("120"));
    }

    // 2. Force Sensor: DMI gate ("Pro WS W790-ACE" refused with 0 EC I/O across poll/readLed/setLed/startLivePolling;
    //    "ROG EDITION 20" allowed!)
    {
        auto ec = std::make_shared<D01MockEc>();
        ec->setByte(3u, 0x00u, 0x03u); ec->setByte(3u, 0x01u, 0x20u);
        ec->setByte(3u, 0x02u, 0x03u); ec->setByte(3u, 0x03u, 0x30u);
        ec->setByte(3u, 0x0cu, 0x03u); ec->setByte(3u, 0x0du, 0x40u);
        ec->setByte(3u, 0x26u, 0x03u); ec->setByte(3u, 0x27u, 0x50u);
        ec->setByte(1u, 0xa0u, 1u);

        R9PanelLiveContext w790Ctx;
        w790Ctx.suppressDialogs = true;
        w790Ctx.transports.ec = ec;
        w790Ctx.transports.dmiBoardName = "Pro WS W790-ACE";

        R9D01ForceSensorHost w790Fs(w790Ctx);
        QCOMPARE(ec->totalIoCount(), 0u); // ZERO ctor I/O!
        QCOMPARE(w790Fs.pollOnce().error, -ENODEV);
        int ledOut = 99;
        QCOMPARE(w790Fs.readLedMode(ledOut), -ENODEV);
        QCOMPARE(ledOut, -1);

        w790Fs.setConfirmHook([](const QString &, const QString &) { return false; });
        QCOMPARE(w790Fs.setLedMode(2), -ECANCELED);
        w790Fs.setConfirmHook([](const QString &, const QString &) { return true; });
        QCOMPARE(w790Fs.setLedMode(2), -ENODEV);
        QCOMPARE(ec->getByte(1u, 0xa0u), static_cast<std::uint8_t>(1u));

        w790Fs.startLivePolling();
        QVERIFY(!w790Fs.innerPanel()->pollTimer()->isActive());
        QCOMPARE(ec->totalIoCount(), 0u); // ZERO EC I/O across ALL refused ops!
        QVERIFY(w790Fs.statusBanner()->text().contains(QStringLiteral("ENODEV")));

        // Supported EDITION 20 board succeeds
        R9PanelLiveContext ed20Ctx;
        ed20Ctx.suppressDialogs = true;
        ed20Ctx.transports.ec = ec;
        ed20Ctx.transports.dmiBoardName = "ROG EDITION 20";

        R9D01ForceSensorHost ed20Fs(ed20Ctx);
        QCOMPARE(ec->totalIoCount(), 0u);
        QCOMPARE(ed20Fs.pollOnce().error, 0);
        QCOMPARE(ed20Fs.readLedMode(ledOut), 0);
        QCOMPARE(ledOut, 1);
        ed20Fs.setConfirmHook([](const QString &, const QString &) { return true; });
        QCOMPARE(ed20Fs.setLedMode(2), 0);
        QCOMPARE(ec->getByte(1u, 0xa0u), static_cast<std::uint8_t>(2u));
    }
}

void R9D01GuiTest::testAmdOnlyIntelGuardsAndEnsureMbSmb() {
    class IntelGuardAndW790SmbBus final : public R8LowLevelBus {
    public:
        explicit IntelGuardAndW790SmbBus(std::shared_ptr<R8Clock> c) : clock_(std::move(c)) {}
        std::atomic<unsigned> hwOpCount{0};
        std::atomic<unsigned> cpuidCount{0};
        std::atomic<unsigned> legacyEfa0Ops{0};
        std::atomic<unsigned> w790Bar4Ops{0};
        std::atomic<unsigned> pchSmbPciReads{0};
        std::uint8_t sts = 0;
        std::uint8_t cmd = 0;
        std::uint8_t slva = 0;
        std::uint8_t d0 = 0;

        int checkpoint() const override { return 0; }
        int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
            ++hwOpCount;
            out = 0;
            if (port >= 0xefa0u && port <= 0xefafu) ++legacyEfa0Ops;
            if (port >= 0x0780u && port <= 0x078fu) {
                ++w790Bar4Ops;
                const std::uint8_t reg = static_cast<std::uint8_t>(port - 0x0780u);
                if (reg == 0x00u) out = sts;
                else if (reg == 0x05u) out = d0;
            }
            return 0;
        }
        int ioWrite(std::uint16_t port, int, std::uint32_t val) override {
            ++hwOpCount;
            if (port >= 0xefa0u && port <= 0xefafu) ++legacyEfa0Ops;
            if (port >= 0x0780u && port <= 0x078fu) {
                ++w790Bar4Ops;
                const std::uint8_t reg = static_cast<std::uint8_t>(port - 0x0780u);
                const std::uint8_t b = static_cast<std::uint8_t>(val & 0xffu);
                if (reg == 0x00u) sts = static_cast<std::uint8_t>(sts & ~b);
                else if (reg == 0x03u) cmd = b;
                else if (reg == 0x04u) slva = b;
                else if (reg == 0x05u) d0 = b;
                else if (reg == 0x02u && (b & 0x40u) != 0u) {
                    const std::uint8_t a = static_cast<std::uint8_t>(slva & 0xfeu);
                    if (a == 0xa0u || a == 0xe0u) {
                        d0 = 0x5au;
                        sts = 0x02u;
                    } else {
                        sts = 0x04u;
                    }
                }
            }
            return 0;
        }
        int ecRead(std::uint8_t, std::uint8_t &out) override { ++hwOpCount; out = 0; return 0; }
        int ecWrite(std::uint8_t, std::uint8_t) override { ++hwOpCount; return 0; }
        int memRead(std::uint64_t, int, std::uint64_t &out) override { ++hwOpCount; out = 0; return 0; }
        int memWrite(std::uint64_t, int, std::uint64_t) override { ++hwOpCount; return 0; }
        int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
            ++hwOpCount;
            if (b == 0u && d == 0u && f == 0u && off == 0x00u) {
                out = 0x09a28086u;
                return 0;
            }
            if (b == 0u && d == 0x1fu && f == 4u) {
                ++pchSmbPciReads;
                if (off == 0x00u) out = 0x7aa38086u;
                else if (off == 0x04u) out = 0x00000003u;
                else if (off == 0x08u) out = 0x0c050011u;
                else if (off == 0x20u) out = 0x00000781u;
                else out = 0u;
                return 0;
            }
            out = 0xffffffffu;
            return 0;
        }
        int pciWrite(unsigned, unsigned, unsigned, std::uint16_t, int, std::uint32_t) override {
            ++hwOpCount;
            return 0;
        }
        int msrRead(unsigned, std::uint32_t, std::uint64_t &out) override { ++hwOpCount; out = 0; return 0; }
        int msrWrite(unsigned, std::uint32_t, std::uint64_t) override { ++hwOpCount; return 0; }
        CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
            ++cpuidCount;
            CpuIdReply r;
            r.error = 0;
            if (leaf == 0u) {
                r.words[0] = 0x20u;
                r.words[1] = 0x756e6547u; // "Genu"
                r.words[3] = 0x49656e69u; // "ineI"
                r.words[2] = 0x6c65746eu; // "ntel"
            }
            return r;
        }
        R8Clock &clock() override { return *clock_; }
    private:
        std::shared_ptr<R8Clock> clock_;
    };

    auto clk = std::make_shared<VirtualTestClock>();
    auto intelBus = std::make_shared<IntelGuardAndW790SmbBus>(clk);
    auto ec = std::make_shared<D01MockEc>();
    auto ecSmb = std::make_shared<D01MockSmbus>();
    seedGptBus(*ecSmb);
    ec->setRegByte(0u, 0x84u, 0x20u, 0x17u);
    ec->setRegByte(0u, 0x90u, 0x20u, 0x17u);

    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.transports.clock = clk;
    ctx.transports.lowLevel = intelBus;
    ctx.transports.ec = ec;
    ctx.transports.ecSmbus = ecSmb;

    R9D01GptMbHost gptHost(ctx);
    R9D01Am5TunersHost tunersHost(ctx);
    R9D01Tr5Vrm0Host vrm0Host(ctx);
    R9D01Tr5Vrm1Host vrm1Host(ctx);

    // STRICT: ZERO ctor I/O (not even cpuid!) across all hosts
    QCOMPARE(intelBus->hwOpCount.load(), 0u);
    QCOMPARE(intelBus->cpuidCount.load(), 0u);
    QCOMPARE(ec->totalIoCount(), 0u);
    QCOMPARE(ecSmb->totalIoCount(), 0u);

    // 1. R9D01GptMbHost refused on GenuineIntel with 0 HW ops
    QCOMPARE(gptHost.probeVrm1(), R8BusProbeStatus::BusError);
    QVERIFY(gptHost.statusBanner()->text().contains(QStringLiteral("ENODEV")));
    QVERIFY(gptHost.statusBanner()->text().contains(QStringLiteral("GenuineIntel")));
    QVERIFY(!gptHost.refresh());
    const unsigned cpuidBeforeGptCancel = intelBus->cpuidCount.load();
    gptHost.setConfirmHook([](const QString &, const QString &) { return false; });
    gptHost.innerPanel()->findChild<QLineEdit *>(QStringLiteral("lineEdit"))->setText(QStringLiteral("1250"));
    gptHost.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton"))->click();
    QCOMPARE(intelBus->cpuidCount.load(), cpuidBeforeGptCancel); // cancel keeps 0 extra CPUID ops!
    gptHost.setConfirmHook([](const QString &, const QString &) { return true; });
    gptHost.innerPanel()->findChild<QPushButton *>(QStringLiteral("pushButton"))->click();
    QVERIFY(gptHost.statusBanner()->text().contains(QStringLiteral("ENODEV")));

    // 2. R9D01Am5TunersHost refused on GenuineIntel (offline meta still allowed!)
    QCOMPARE(tunersHost.refresh().error, -ENODEV);
    QVERIFY(tunersHost.statusBanner()->text().contains(QStringLiteral("GenuineIntel")));
    const unsigned cpuidBeforeTunerCancel = intelBus->cpuidCount.load();
    tunersHost.setConfirmHook([](const QString &, const QString &) { return false; });
    QCOMPARE(tunersHost.applyToHardware().error, -ECANCELED);
    QCOMPARE(intelBus->cpuidCount.load(), cpuidBeforeTunerCancel);
    tunersHost.setConfirmHook([](const QString &, const QString &) { return true; });
    QCOMPARE(tunersHost.applyToHardware().error, -ENODEV);
    tunersHost.showMetadata();
    QVERIFY(tunersHost.statusBanner()->text().contains(QStringLiteral("11")));

    // 3. R9D01Tr5Vrm0Host & R9D01Tr5Vrm1Host refused on GenuineIntel
    QCOMPARE(vrm0Host.initializeVrm().error, -ENODEV);
    QCOMPARE(vrm0Host.refresh().error, -ENODEV);
    vrm0Host.setConfirmHook([](const QString &, const QString &) { return false; });
    QCOMPARE(vrm0Host.applyRail(0).error, -ECANCELED);
    vrm0Host.setConfirmHook([](const QString &, const QString &) { return true; });
    QCOMPARE(vrm0Host.applyRail(0).error, -ENODEV);

    QCOMPARE(vrm1Host.initializeVrm().error, -ENODEV);
    QCOMPARE(vrm1Host.refresh().error, -ENODEV);
    vrm1Host.setConfirmHook([](const QString &, const QString &) { return false; });
    QCOMPARE(vrm1Host.applyRail(1).error, -ECANCELED);
    vrm1Host.setConfirmHook([](const QString &, const QString &) { return true; });
    QCOMPARE(vrm1Host.applyRail(1).error, -ENODEV);

    QCOMPARE(intelBus->hwOpCount.load(), 0u);
    QCOMPARE(ec->totalIoCount(), 0u);
    QCOMPARE(ecSmb->totalIoCount(), 0u);

    // 4. R9D01DramRgbHost: explicit amd-fch-smb (idx==1) refused on GenuineIntel (0 HW ops),
    //    while auto (idx==0) & mbsmb (idx==2) discover W790 BAR4 0x0780 via ensureMbSmb()!
    R9PanelLiveContext dramCtx;
    dramCtx.suppressDialogs = true;
    dramCtx.transports = makeR9LiveTransportBundleFromBus(intelBus, R9LiveTransportConfig(), clk);
    R9D01DramRgbHost dramHost(dramCtx);
    QCOMPARE(intelBus->hwOpCount.load(), 0u); // ZERO ctor I/O!

    QVERIFY(dramHost.selectBus(QStringLiteral("amd-fch-smb")));
    QCOMPARE(intelBus->hwOpCount.load(), 0u);
    const auto amdPr = dramHost.probe();
    QCOMPARE(amdPr.error, -ENODEV);
    QCOMPARE(amdPr.boundary, std::string("amd_only"));
    QVERIFY(dramHost.statusBanner()->text().contains(QStringLiteral("ENODEV")));
    QVERIFY(dramHost.statusBanner()->text().contains(QStringLiteral("GenuineIntel")));
    QCOMPARE(intelBus->hwOpCount.load(), 0u);

    // Auto & mbsmb on GenuineIntel W790 discover BAR4 0x0780 via ensureMbSmb() (0 touches to 0xefa0!)
    QVERIFY(dramHost.selectBus(QStringLiteral("auto")));
    const auto intelPr = dramHost.probe();
    QCOMPARE(intelPr.error, 0);
    QCOMPARE(intelPr.dimmSlots.size(), static_cast<std::size_t>(1u));
    QCOMPARE(intelPr.dimmSlots[0].rgbAddr, static_cast<std::uint8_t>(0xe0u));
    QVERIFY(intelBus->pchSmbPciReads.load() >= 1u);
    QVERIFY(intelBus->w790Bar4Ops.load() > 0u);
    QCOMPARE(intelBus->legacyEfa0Ops.load(), 0u);

    // Switching back to amd-fch-smb after probing slots: apply & dark refuse cleanly with -ENODEV and 0 new HW ops!
    QVERIFY(dramHost.selectBus(QStringLiteral("amd-fch-smb")));
    const unsigned hwBeforeAmdApply = intelBus->hwOpCount.load();
    dramHost.setConfirmHook([](const QString &, const QString &) { return false; });
    QVERIFY(!dramHost.applyCurrentSelection());
    QCOMPARE(dramHost.lastApplyError(), -ECANCELED);
    QCOMPARE(intelBus->hwOpCount.load(), hwBeforeAmdApply);

    dramHost.setConfirmHook([](const QString &, const QString &) { return true; });
    QVERIFY(!dramHost.applyCurrentSelection());
    QCOMPARE(dramHost.lastApplyError(), -ENODEV);
    QVERIFY(!dramHost.applyDarkAll());
    QCOMPARE(dramHost.lastApplyError(), -ENODEV);
    QCOMPARE(intelBus->hwOpCount.load(), hwBeforeAmdApply);
}

QTEST_MAIN(R9D01GuiTest)
#include "r9_d01_gui_test.moc"
