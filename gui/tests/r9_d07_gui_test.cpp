// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d07_intel_ctl_widget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFile>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::core::r84_s04a;
using namespace octool::gui;

namespace {

class MockD07Clock final : public R8Clock {
public:
    std::uint64_t now = 1000u;
    unsigned delayCalls = 0u;

    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        now += us;
        ++delayCalls;
        return 0;
    }
};

struct MsrWriteRecord {
    unsigned cpu;
    std::uint32_t reg;
    std::uint64_t value;
    MsrWriteRecord(unsigned c = 0u, std::uint32_t r = 0u, std::uint64_t v = 0u)
        : cpu(c), reg(r), value(v) {}
};

struct MemWriteRecord {
    std::uint64_t phys;
    int width;
    std::uint64_t value;
    MemWriteRecord(std::uint64_t p = 0u, int w = 0, std::uint64_t v = 0u)
        : phys(p), width(w), value(v) {}
};

class MockD07Bus final : public R8LowLevelBus {
public:
    MockD07Clock clk;
    unsigned readCount = 0u;
    unsigned nonCpuidReadCount = 0u;
    unsigned writeCount = 0u;
    std::string cpuidVendor;
    std::uint32_t cpuidMaxLeaf = 0x16u;
    std::uint32_t cpuidLeaf1Eax = 0u;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::array<std::uint32_t, 4>> cpuidExtra;
    std::map<std::uint32_t, std::uint64_t> msrMap;
    std::map<std::uint64_t, std::uint64_t> memMap;
    std::map<std::uint64_t, std::uint32_t> pciMap;
    std::map<std::uint32_t, std::uint32_t> ocmbGetReplies;
    std::uint64_t lastOcmbReadback = 0u;
    std::vector<MsrWriteRecord> msrWrites;
    std::vector<MemWriteRecord> memWrites;

    static std::uint64_t pciKey(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) {
        return (static_cast<std::uint64_t>(bus) << 32) |
               (static_cast<std::uint64_t>(dev) << 24) |
               (static_cast<std::uint64_t>(fn) << 16) |
               static_cast<std::uint64_t>(off);
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t, int, std::uint32_t &out) override {
        ++readCount;
        ++nonCpuidReadCount;
        out = 0u;
        return 0;
    }
    int ioWrite(std::uint16_t, int, std::uint32_t) override {
        ++writeCount;
        return 0;
    }
    int ecRead(std::uint8_t, std::uint8_t &out) override {
        ++readCount;
        ++nonCpuidReadCount;
        out = 0u;
        return 0;
    }
    int ecWrite(std::uint8_t, std::uint8_t) override {
        ++writeCount;
        return 0;
    }
    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        ++readCount;
        ++nonCpuidReadCount;
        const auto it = memMap.find(phys);
        out = (it != memMap.end()) ? it->second : 0u;
        return 0;
    }
    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        ++writeCount;
        memMap[phys] = ((phys & 0xFFFFu) == 0x5da4u) ? (value & 0x7FFFFFFFULL) : value;
        memWrites.push_back(MemWriteRecord(phys, width, value));
        return 0;
    }
    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int, std::uint32_t &out) override {
        ++readCount;
        ++nonCpuidReadCount;
        const auto it = pciMap.find(pciKey(bus, dev, fn, off));
        out = (it != pciMap.end()) ? it->second : 0u;
        return 0;
    }
    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int, std::uint32_t value) override {
        ++writeCount;
        pciMap[pciKey(bus, dev, fn, off)] = value;
        return 0;
    }
    int msrRead(unsigned, std::uint32_t reg, std::uint64_t &out) override {
        ++readCount;
        ++nonCpuidReadCount;
        if (reg == 0x150u) {
            out = lastOcmbReadback;
            return 0;
        }
        const auto it = msrMap.find(reg);
        out = (it != msrMap.end()) ? it->second : 0u;
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        ++writeCount;
        msrWrites.push_back(MsrWriteRecord(cpu, reg, value));
        if (reg == 0x150u) {
            const std::uint32_t cmdHi = static_cast<std::uint32_t>((value >> 32) & 0xffffffffu);
            const std::uint32_t dataLo = static_cast<std::uint32_t>(value & 0xffffffffu);
            const auto it = ocmbGetReplies.find(cmdHi);
            if (it != ocmbGetReplies.end()) {
                lastOcmbReadback = static_cast<std::uint64_t>(it->second);
            } else {
                // Ready (bit 63 = 0, completion status = 0) with echoed payload or granular step code 3 (33.33 MHz).
                const std::uint32_t baseCmd = cmdHi & 0xffu;
                if (baseCmd == 0x26u) {
                    lastOcmbReadback = 3u; // stepCode=3 -> 33.33 MHz
                } else {
                    lastOcmbReadback = static_cast<std::uint64_t>(dataLo);
                }
            }
            return 0;
        }
        msrMap[reg] = value;
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t subleaf) override {
        ++readCount;
        CpuIdReply r;
        const auto extIt = cpuidExtra.find(std::make_pair(leaf, subleaf));
        if (extIt != cpuidExtra.end()) {
            for (int i = 0; i < 4; ++i) r.words[i] = extIt->second[static_cast<std::size_t>(i)];
            return r;
        }
        if (!cpuidVendor.empty() && leaf == 0u) {
            r.words[0] = cpuidMaxLeaf;
            std::uint32_t v[3] = {0u, 0u, 0u};
            const std::size_t n = cpuidVendor.size() < 12u ? cpuidVendor.size() : 12u;
            std::memcpy(v, cpuidVendor.data(), n);
            r.words[1] = v[0]; // EBX
            r.words[3] = v[1]; // EDX
            r.words[2] = v[2]; // ECX
        } else if (leaf == 1u && cpuidLeaf1Eax != 0u) {
            r.words[0] = cpuidLeaf1Eax;
        }
        return r;
    }
    R8Clock &clock() override { return clk; }

    bool sawOcmbCmd(std::uint32_t cmdHi) const {
        for (std::size_t i = 0u; i < msrWrites.size(); ++i) {
            if (msrWrites[i].reg == 0x150u) {
                const std::uint32_t hi = static_cast<std::uint32_t>((msrWrites[i].value >> 32) & 0xffffffffu);
                if (hi == cmdHi) return true;
            }
        }
        return false;
    }

    bool sawMsrWrite(std::uint32_t reg) const {
        for (std::size_t i = 0u; i < msrWrites.size(); ++i) {
            if (msrWrites[i].reg == reg) return true;
        }
        return false;
    }

    bool sawMemWrite(std::uint64_t phys) const {
        for (std::size_t i = 0u; i < memWrites.size(); ++i) {
            if (memWrites[i].phys == phys) return true;
        }
        return false;
    }
};

class MockD07Ec final : public R8EcTransport {
public:
    unsigned readCount = 0u;
    unsigned writeCount = 0u;
    unsigned stopCount = 0u;
    unsigned startCount = 0u;
    std::map<std::uint16_t, std::uint8_t> ram;

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        ++readCount;
        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | offset);
        const auto it = ram.find(k);
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ++writeCount;
        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<std::uint16_t>(bank) << 8) | offset);
        ram[k] = value;
        return 0;
    }
    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t hi = 0u;
        std::uint8_t lo = 0u;
        (void)readEcRamByte(bank, offset, hi);
        (void)readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), lo);
        out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(hi) << 8) | lo);
        return 0;
    }
    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        (void)writeEcRamByte(bank, offset, static_cast<std::uint8_t>((value >> 8) & 0xffu));
        return writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), static_cast<std::uint8_t>(value & 0xffu));
    }
    int stopEc() override {
        ++stopCount;
        return 0;
    }
    int startEc() override {
        ++startCount;
        return 0;
    }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *buf, std::size_t len) override {
        ++readCount;
        if (buf) {
            for (std::size_t i = 0u; i < len; ++i) buf[i] = 0u;
            if (len >= 1u) buf[0] = 100u; // 100 MHz clockgen divider safe readback
        }
        return 0;
    }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override {
        ++writeCount;
        return 0;
    }
};

class MockD07Smbus final : public R8SmbusI2cTransport {
public:
    unsigned readCount = 0u;
    unsigned writeCount = 0u;
    std::map<std::uint8_t, R8BusProbeStatus> probeOverrides;
    std::set<std::uint8_t> writtenAddrs;
    std::map<std::uint8_t, std::uint8_t> pages;
    std::map<std::uint32_t, std::uint8_t> bytes;
    std::map<std::uint32_t, std::uint16_t> words;
    std::map<std::uint32_t, std::vector<std::uint8_t>> blocks;

    static std::uint32_t key(std::uint8_t addr, std::uint8_t page, std::uint8_t cmd) {
        return (static_cast<std::uint32_t>(addr) << 16) |
               (static_cast<std::uint32_t>(page) << 8) |
               static_cast<std::uint32_t>(cmd);
    }

    std::uint8_t curPage(std::uint8_t addr) const {
        const auto it = pages.find(addr);
        return (it != pages.end()) ? it->second : 0u;
    }

    R8BusProbeStatus probeAddress(std::uint8_t addr, R8BusStatus *diag) override {
        ++readCount;
        if (diag) *diag = R8BusStatus();
        const auto it = probeOverrides.find(addr);
        return (it != probeOverrides.end()) ? it->second : R8BusProbeStatus::Hit;
    }
    int readByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t &out, R8BusStatus *diag) override {
        ++readCount;
        if (diag) *diag = R8BusStatus();
        const auto it = bytes.find(key(addr, curPage(addr), cmd));
        if (it != bytes.end()) {
            out = it->second;
        } else {
            const auto it0 = bytes.find(key(addr, 0u, cmd));
            out = (it0 != bytes.end()) ? it0->second : 0u;
        }
        return 0;
    }
    int writeByte(std::uint8_t addr, std::uint8_t cmd, std::uint8_t val, R8BusStatus *diag) override {
        ++writeCount;
        writtenAddrs.insert(addr);
        if (diag) *diag = R8BusStatus();
        if (cmd == 0x00u) {
            pages[addr] = val;
        } else {
            bytes[key(addr, curPage(addr), cmd)] = val;
        }
        return 0;
    }
    int readWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t &out, R8BusStatus *diag) override {
        ++readCount;
        if (diag) *diag = R8BusStatus();
        const auto it = words.find(key(addr, curPage(addr), cmd));
        out = (it != words.end()) ? it->second : 0u;
        return 0;
    }
    int writeWord(std::uint8_t addr, std::uint8_t cmd, std::uint16_t val, R8BusStatus *diag) override {
        ++writeCount;
        if (diag) *diag = R8BusStatus();
        words[key(addr, curPage(addr), cmd)] = val;
        return 0;
    }
    int readBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                  std::uint8_t *out, std::size_t outLen, R8BusStatus *diag) override {
        ++readCount;
        if (diag) *diag = R8BusStatus();
        if (!cmd || cmdLen == 0u || !out) return -EINVAL;
        const auto it = blocks.find(key(addr, curPage(addr), cmd[0]));
        for (std::size_t i = 0u; i < outLen; ++i) {
            out[i] = (it != blocks.end() && i < it->second.size()) ? it->second[i] : 0u;
        }
        return 0;
    }
    int writeBlock(std::uint8_t addr, const std::uint8_t *cmd, std::size_t cmdLen,
                   const std::uint8_t *data, std::size_t dataLen, R8BusStatus *diag) override {
        ++writeCount;
        if (diag) *diag = R8BusStatus();
        if (!cmd || cmdLen == 0u) return -EINVAL;
        std::vector<std::uint8_t> vec;
        if (data && dataLen > 0u) vec.assign(data, data + dataLen);
        blocks[key(addr, curPage(addr), cmd[0])] = vec;
        return 0;
    }
    int resetController() override { return 0; }
};

class MockD07Sysfs final : public R8SysfsTransport {
public:
    unsigned listCount = 0u;
    unsigned writeCount = 0u;
    std::vector<MockPciSysfsDevice> devices;
    std::vector<std::pair<std::string, std::string>> writes;

    MockD07Sysfs() {
        devices.push_back(MockPciSysfsDevice("0000:00:0b.0", "0x8086", "0xd71d", true, true, true));
    }

    int listPciDevices(std::vector<MockPciSysfsDevice> &out) override {
        ++listCount;
        out = devices;
        return 0;
    }
    int writeSysfs(const std::string &path, const std::string &value) override {
        ++writeCount;
        writes.push_back(std::make_pair(path, value));
        return 0;
    }
};

R9PanelLiveContext makeMockContext(const std::shared_ptr<MockD07Bus> &bus,
                                   const std::shared_ptr<MockD07Ec> &ec,
                                   const std::shared_ptr<MockD07Smbus> &smbus,
                                   const std::shared_ptr<MockD07Sysfs> &sysfs) {
    R9PanelLiveContext ctx;
    ctx.initialCpu = 0u;
    ctx.suppressDialogs = true;
    ctx.transports.lowLevel = bus;
    ctx.transports.ec = ec;
    ctx.transports.ecSmbus = smbus;
    ctx.transports.mbSmb = smbus;
    ctx.transports.pciSysfs = sysfs;
    return ctx;
}

} // namespace

class R9D07GuiTest : public QObject {
    Q_OBJECT
private slots:
    void constructorZeroIoAndCatalogParity();
    void launchAuditAndGnrSpDetection();
    void nvlStatusAndLvrQ13Guard();
    void gnrVidTableAndCurveRender();
    void writeConfirmationGateBlocksAllHardwareWrites();
    void applyVoltageRatiosFabricNpuNguGtWaterPresetLive();
    void gnrSpApplyVoltageDirectRailMapping();
    void arrowLakeVoltageRoutingAndEnvDialogSuppression();
    void profileSaveLoadFormatsAndQ18Guard();
    void w790W890Z790GapsOfflineCaptureAndExport();
    void amdHostRefusalGuardsAllLiveActions();
    void sprWsGuardsAndW790OptionalMcVccd();
};

void R9D07GuiTest::constructorZeroIoAndCatalogParity() {
    const R9ParityEntry *entry = findR9ParityByGuiObject("r9D07IntelCtlPanel");
    QVERIFY(entry != nullptr);
    QCOMPARE(QString::fromStdString(entry->featureId), QStringLiteral("r9.d07.intel_ctl"));
    QCOMPARE(QString::fromStdString(entry->cliCommand), QStringLiteral("r9-intel-ctl"));
    QCOMPARE(static_cast<int>(entry->cliSubcommands.size()), 13);
    QCOMPARE(entry->safety, R9WriteSafety::ExplicitApplyConfirm);

    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    QCOMPARE(panel.objectName(), QStringLiteral("r9D07IntelCtlPanel"));

    // ZERO hardware / sysfs / timer I/O in constructor!
    QCOMPARE(bus->readCount, 0u);
    QCOMPARE(bus->writeCount, 0u);
    QCOMPARE(ec->readCount, 0u);
    QCOMPARE(ec->writeCount, 0u);
    QCOMPARE(ec->stopCount, 0u);
    QCOMPARE(smbus->readCount, 0u);
    QCOMPARE(smbus->writeCount, 0u);
    QCOMPARE(sysfs->listCount, 0u);
    QCOMPARE(sysfs->writeCount, 0u);
    QVERIFY(panel.statusText().contains(QStringLiteral("No hardware I/O"), Qt::CaseInsensitive));
}

void R9D07GuiTest::launchAuditAndGnrSpDetection() {
    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));

    auto *amd = panel.findChild<QCheckBox *>(QStringLiteral("d07AuditAmdCheck"));
    auto *nvl = panel.findChild<QCheckBox *>(QStringLiteral("d07AuditNvlCheck"));
    auto *gnr = panel.findChild<QCheckBox *>(QStringLiteral("d07AuditGnrCheck"));
    auto *ocLock = panel.findChild<QCheckBox *>(QStringLiteral("d07AuditOcLockCheck"));
    auto *auditBtn = panel.findChild<QPushButton *>(QStringLiteral("d07LaunchAuditBtn"));
    auto *detectBtn = panel.findChild<QPushButton *>(QStringLiteral("d07DetectGnrBtn"));
    QVERIFY(amd && nvl && gnr && ocLock && auditBtn && detectBtn);

    // 1. NVL unlocked -> intel_ctl6 writable
    amd->setChecked(false);
    nvl->setChecked(true);
    ocLock->setChecked(false);
    auditBtn->click();
    QCOMPARE(QString::fromStdString(panel.lastLaunchDecision().targetClass), QStringLiteral("intel_ctl6"));
    QVERIFY(!panel.lastLaunchDecision().restrictedReadOnly);

    // 2. NVL locked -> intel_ctl6 restricted read-only
    ocLock->setChecked(true);
    auditBtn->click();
    QCOMPARE(QString::fromStdString(panel.lastLaunchDecision().targetClass), QStringLiteral("intel_ctl6"));
    QVERIFY(panel.lastLaunchDecision().restrictedReadOnly);
    QVERIFY(panel.lastLaunchDecision().warningShown);

    // 3. GNR-SP -> intel_ctl5
    nvl->setChecked(false);
    gnr->setChecked(true);
    auditBtn->click();
    QCOMPARE(QString::fromStdString(panel.lastLaunchDecision().targetClass), QStringLiteral("intel_ctl5"));

    // 4. AMD -> -ENOTSUP
    amd->setChecked(true);
    auditBtn->click();
    QCOMPARE(panel.lastLaunchDecision().error, -ENOTSUP);
    QVERIFY(!panel.lastLaunchDecision().launched);

    // 5. GNR-SP PCI audit (0x09a0 with 1x 8086:3258 -> R8=true, Legacy=false)
    detectBtn->click();
    QVERIFY(panel.statusText().contains(QStringLiteral("R8=true")));
    QVERIFY(panel.statusText().contains(QStringLiteral("Legacy=false")));

    // Zero live hardware I/O for launch-audit!
    QCOMPARE(bus->readCount, 0u);
    QCOMPARE(bus->writeCount, 0u);
}

void R9D07GuiTest::nvlStatusAndLvrQ13Guard() {
    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    bus->pciMap[MockD07Bus::pciKey(0u, 0u, 0u, 0x48u)] = 0xfed10001u;
    bus->pciMap[MockD07Bus::pciKey(0u, 0u, 0u, 0x4cu)] = 0u;
    bus->pciMap[MockD07Bus::pciKey(0u, 4u, 0u, 0x00u)] = 0x461d8086u;
    bus->ocmbGetReplies[0x80000005u] = 0x11223344u;
    bus->ocmbGetReplies[0x80000205u] = 0x55667788u;
    // SA Perf: IPU=42 (<<27), low=100, step=5 (bit8=0), hi=100 -> SAV = 1000 mV
    bus->memMap[0xfed10000ULL + 0x5918ULL] = (UINT64_C(42) << 27) | (UINT64_C(100) << 9) | UINT64_C(100);
    bus->memMap[0xfed10000ULL + 0x5848ULL] = (UINT64_C(36) << 56) | (UINT64_C(24) << 24); // SAF=36, SA=24 (R10-D0708-07)
    bus->memMap[0xfe000000ULL + 0x1f64ULL] = 0x02ULL;       // Bandgap bypass bit 1 = 1
    bus->memMap[0xfed10000ULL + 0x12908ULL] = 0x00000028ULL; // MemSS QCLK=40
    bus->memMap[0xfed10000ULL + 0xe088ULL] = 0x01ULL;        // Geardown=1
    bus->memMap[0xfed10000ULL + 0x2804ULL] = (UINT64_C(2) << 27) | (UINT64_C(5) << 23) | (UINT64_C(1) << 21);
    bus->msrMap[0x196u] = (UINT64_C(400) << 16) | UINT64_C(300); // 300*16.67 MHz, 400*2.5=1000 mV

    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    auto *nvlBtn = panel.findChild<QPushButton *>(QStringLiteral("d07NvlStatusBtn"));
    auto *nvlTable = panel.findChild<QTableWidget *>(QStringLiteral("d07NvlStatusTable"));
    auto *lvrIdx = panel.findChild<QSpinBox *>(QStringLiteral("d07NvlLvrIdxSpin"));
    auto *lvrBtn = panel.findChild<QPushButton *>(QStringLiteral("d07NvlLvrBtn"));
    auto *lvrLabel = panel.findChild<QLabel *>(QStringLiteral("d07NvlLvrResultLabel"));
    QVERIFY(nvlBtn && nvlTable && lvrIdx && lvrBtn && lvrLabel);

    nvlBtn->click();
    QVERIFY(!panel.lastStatusWasError());
    QCOMPARE(nvlTable->rowCount(), 12);
    QCOMPARE(nvlTable->item(1, 1)->text(), QStringLiteral("Present"));
    QCOMPARE(nvlTable->item(4, 1)->text(), QStringLiteral("42"));
    QCOMPARE(nvlTable->item(5, 1)->text(), QStringLiteral("1000 mV"));
    QVERIFY(nvlTable->item(6, 1)->text().contains(QStringLiteral("SAF=36, SA=24")));
    QCOMPARE(nvlTable->item(8, 1)->text(), QStringLiteral("40"));

    // Valid LVR index 1 (raw=512 -> 800 * 5 / 4 = 1000 mV)
    lvrIdx->setValue(1);
    lvrBtn->click();
    QVERIFY(!panel.lastStatusWasError());
    QCOMPARE(lvrLabel->text(), QStringLiteral("LVR[1] = 1000 mV"));

    // Q13 OOB LVR index 5 -> safely rejected with -EINVAL
    lvrIdx->setValue(5);
    lvrBtn->click();
    QVERIFY(panel.lastStatusWasError());
    QCOMPARE(panel.lastError(), -EINVAL);
}

void R9D07GuiTest::gnrVidTableAndCurveRender() {
    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    auto *buildBtn = panel.findChild<QPushButton *>(QStringLiteral("d07BuildVidTableBtn"));
    auto *coreTable = panel.findChild<QTableWidget *>(QStringLiteral("d07VidCoreTable"));
    auto *ringTable = panel.findChild<QTableWidget *>(QStringLiteral("d07VidRingTable"));
    QVERIFY(buildBtn && coreTable && ringTable);

    buildBtn->click();
    QVERIFY(!panel.lastStatusWasError());
    QCOMPARE(coreTable->rowCount(), 8);
    QCOMPARE(ringTable->rowCount(), 2);
    QCOMPARE(coreTable->item(0, 0)->text(), QStringLiteral("*Core0"));
    QCOMPARE(coreTable->item(2, 0)->text(), QStringLiteral("Core2"));

    QVERIFY(panel.vidCurveWidget() != nullptr);
    panel.vidCurveWidget()->resize(400, 220);
    const QPixmap shot = panel.vidCurveWidget()->grab();
    QVERIFY(!shot.isNull());
    QVERIFY(panel.vidCurveWidget()->paintCount() >= 1u);

    // Mismatched lengths cleanly rejected
    auto *vidsEdit = panel.findChild<QLineEdit *>(QStringLiteral("d07VidCoreVidsEdit"));
    QVERIFY(vidsEdit != nullptr);
    vidsEdit->setText(QStringLiteral("1100, 1120"));
    buildBtn->click();
    QVERIFY(panel.lastStatusWasError());
    QCOMPARE(panel.lastError(), -EINVAL);
}

void R9D07GuiTest::writeConfirmationGateBlocksAllHardwareWrites() {
    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    int confirmCalls = 0;
    panel.setConfirmHook([&confirmCalls](const QString &, const QString &) {
        ++confirmCalls;
        return false;
    });

    static const char *const kWriteButtons[] = {
        "d07ApplyVoltageBtn",
        "d07ApplyRatiosBtn",
        "d07SynchPBtn",
        "d07SynchEBtn",
        "d07ApplyRingBtn",
        "d07ApplySpecificCoresBtn",
        "d07ApplyFabricBtn",
        "d07ApplyNpuBtn",
        "d07ApplyNguBtn",
        "d07ApplyGtBtn",
        "d07ApplyMemssBtn",
        "d07ApplyBclkBtn",
        "d07WriteSettingBtn",
        "d07WaterPresetBtn",
        "d07W790ApplyBtn",
        "d07W890ApplyBtn",
        "d07W890DisOcpBtn",
        "d07Z790Domain2Btn"
    };
    const std::size_t kBtnCount = sizeof(kWriteButtons) / sizeof(kWriteButtons[0]);
    for (std::size_t i = 0u; i < kBtnCount; ++i) {
        auto *btn = panel.findChild<QPushButton *>(QString::fromLatin1(kWriteButtons[i]));
        QVERIFY2(btn != nullptr, kWriteButtons[i]);
        btn->click();
        QCOMPARE(panel.lastError(), -ECANCELED);
    }

    // Live profile load also blocked when confirmation denied
    QVERIFY(!panel.loadProfileFromPath(QStringLiteral("dummy.pro"), true));
    QCOMPARE(panel.lastError(), -ECANCELED);

    QCOMPARE(confirmCalls, static_cast<int>(kBtnCount) + 1);
    QCOMPARE(bus->writeCount, 0u);
    QCOMPARE(ec->writeCount, 0u);
    QCOMPARE(smbus->writeCount, 0u);
    QCOMPARE(sysfs->writeCount, 0u);
}

void R9D07GuiTest::applyVoltageRatiosFabricNpuNguGtWaterPresetLive() {
    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    // Seed NPU GET readback low = 0 (verifying 0x26600 default upper template preservation)
    bus->ocmbGetReplies[0x80000810u] = 0u;
    bus->msrMap[0x610u] = 0u;

    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    // 1. apply-voltage (Delta-46 #42: domain 0 = P-cores 0..3 only; domain 1 = E-cores 4..7 only; offset = 0x80000033)
    QVERIFY(panel.applyVoltage());
    QVERIFY(bus->sawOcmbCmd(0x80000011u));
    QVERIFY(!bus->sawOcmbCmd(0x80000011u | (4u << 13)));

    bus->msrWrites.clear();
    auto *voltDomCombo = panel.findChild<QComboBox *>(QStringLiteral("d07VoltageDomainCombo"));
    auto *voltModeCombo = panel.findChild<QComboBox *>(QStringLiteral("d07VoltageModeCombo"));
    auto *voltMvEdit = panel.findChild<QLineEdit *>(QStringLiteral("d07VoltageMvEdit"));
    QVERIFY(voltDomCombo && voltModeCombo && voltMvEdit);
    voltDomCombo->setCurrentIndex(1); // 0 IA ECore [CU0/CU1]
    voltModeCombo->setCurrentIndex(2); // Offset
    voltMvEdit->setText(QStringLiteral("-25"));
    QVERIFY(panel.applyVoltage());
    QVERIFY(bus->sawOcmbCmd(0x80000033u | (4u << 13)));
    QVERIFY(!bus->sawOcmbCmd(0x80000033u));
    voltDomCombo->setCurrentIndex(0);
    voltModeCombo->setCurrentIndex(0);
    voltMvEdit->setText(QStringLiteral("1200"));

    // 2. apply-ratios (NVL TRL + MSR 0x1ad/0x1ae/0x650/0x651/0x199)
    QVERIFY(panel.applyRatios());
    QVERIFY(bus->sawMsrWrite(0x1adu));
    QVERIFY(bus->sawMsrWrite(0x650u));
    QVERIFY(bus->sawMsrWrite(0x199u));

    // 3. Synch All P (fractional 54.5 -> D07-BUG-1 0x8000001c/1d) & Dual-CCD Ring (D07-BUG-5) & Specific Cores (Q17)
    bus->msrWrites.clear();
    QVERIFY(panel.applySynchAllP());
    QVERIFY(bus->sawOcmbCmd(0x8000001cu));
    QVERIFY(bus->sawOcmbCmd(0x8000001du));
    QVERIFY(panel.applySynchAllE());
    bus->msrWrites.clear();
    QVERIFY(panel.applyRingRatio());
    QVERIFY(bus->sawOcmbCmd(0x80000210u));
    QVERIFY(bus->sawOcmbCmd(0x80000211u));
    QVERIFY(bus->sawOcmbCmd(0x80000210u | (2u << 13)));
    QVERIFY(bus->sawOcmbCmd(0x80000211u | (2u << 13)));
    auto *coreTable = panel.findChild<QTableWidget *>(QStringLiteral("d07SpecificCoreTable"));
    QVERIFY(coreTable != nullptr && coreTable->rowCount() > 0);
    coreTable->item(0, 6)->setText(QStringLiteral("54.5123451"));
    panel.toggleSpecificCoreSort();
    panel.toggleSpecificCoreSort();
    panel.synchSpecificCoreOverrides();
    QVERIFY(panel.applySpecificCores());
    QVERIFY(panel.statusText().contains(QStringLiteral("Q17")));

    // 4. apply-fabric
    QVERIFY(panel.applyFabric());
    QVERIFY(bus->sawOcmbCmd(0x80000211u));
    QVERIFY(bus->sawMsrWrite(0x620u));

    // 5. apply-npu (fixed PCI 0x8086:0xd71d unbind + OCMB 0x80000810/0x80000811 + rebind)
    QVERIFY(panel.applyNpu());
    QVERIFY(panel.lastNpuApplyResult().applied);
    QCOMPARE(panel.lastNpuApplyResult().setMailboxCmdHigh, static_cast<std::uint32_t>(0x80000811u));
    QCOMPARE(panel.lastNpuApplyResult().setPayloadLow, static_cast<std::uint32_t>(0x26600u | 28u));
    QVERIFY(sysfs->writes.size() >= 3u);
    QVERIFY(sysfs->writes[0].first.find("unbind") != std::string::npos);

    // 6. apply-ngu (Q10 safe base+offset MMIO 0xfed15da0 / 0xfed15da4)
    QVERIFY(panel.applyNgu());
    QVERIFY(bus->sawOcmbCmd(0x80000711u));
    QVERIFY(bus->sawMemWrite(0xfed15da0ULL));
    QVERIFY(bus->sawMemWrite(0xfed15da4ULL));

    // 7. apply-gt (OCMB 0x80000111)
    QVERIFY(panel.applyGt());
    QVERIFY(bus->sawOcmbCmd(0x80000111u));

    // 8. ARL MemSS (Q05 RUN_BUSY bit 31 = 0x80000610/0x80000611)
    QVERIFY(panel.applyMemss());
    QVERIFY(bus->sawOcmbCmd(0x80000611u));

    // 9. Q03 NULL clkgen guard on non-zero PCIe BCLK
    auto *pcieBclk = panel.findChild<QLineEdit *>(QStringLiteral("d07BclkPcieEdit"));
    QVERIFY(pcieBclk != nullptr);
    pcieBclk->setText(QStringLiteral("101.5"));
    QVERIFY(!panel.applyBclk());
    QCOMPARE(panel.lastError(), -ENODEV);

    // 10. water-preset ("Intel Xeon 6980P" -> baseSp=128, PL1/PL2=600W)
    panel.setPlatformInfo(QStringLiteral("Generic Board"), QStringLiteral("Intel Xeon 6980P"));
    QVERIFY(panel.applyWaterPreset());
    QCOMPARE(panel.lastWaterPreset().baseSp, 128);
    QCOMPARE(panel.lastWaterPreset().pl1Pl2Watts, static_cast<std::uint32_t>(600u));
    QVERIFY(bus->sawMsrWrite(0x610u));
}

void R9D07GuiTest::gnrSpApplyVoltageDirectRailMapping() {
    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    panel.setConfirmHook([](const QString &, const QString &) { return true; });
    panel.setGeneration(R9D07IntelCtlPanel::Generation::GraniteRapidsCtl5);

    auto *domCombo = panel.findChild<QComboBox *>(QStringLiteral("d07VoltageDomainCombo"));
    auto *mvEdit = panel.findChild<QLineEdit *>(QStringLiteral("d07VoltageMvEdit"));
    QVERIFY(domCombo && mvEdit);
    QCOMPARE(domCombo->count(), 10);

    // GNR-SP domainIdx=1 ("1 GT") MUST map directly 1:1 to OCMB 0x80000110 / 0x80000111 (NOT 0x80000011)!
    domCombo->setCurrentIndex(1);
    mvEdit->setText(QStringLiteral("1150"));
    QVERIFY(panel.applyVoltage());
    QVERIFY(bus->sawOcmbCmd(0x80000110u));
    QVERIFY(bus->sawOcmbCmd(0x80000111u));
    QVERIFY(!bus->sawOcmbCmd(0x80000011u));

    // GNR-SP domainIdx=9 ("9 VCC_INF") MUST map directly 1:1 to OCMB 0x80000910 / 0x80000911 (NOT 0x80000811)!
    bus->msrWrites.clear();
    domCombo->setCurrentIndex(9);
    mvEdit->setText(QStringLiteral("1050"));
    QVERIFY(panel.applyVoltage());
    QVERIFY(bus->sawOcmbCmd(0x80000910u));
    QVERIFY(bus->sawOcmbCmd(0x80000911u));
    QVERIFY(!bus->sawOcmbCmd(0x80000811u));

    // Invalid voltage rejected cleanly with ZERO hardware writes
    const unsigned writesBeforeInvalid = bus->writeCount;
    mvEdit->setText(QStringLiteral("5000"));
    QVERIFY(!panel.applyVoltage());
    QCOMPARE(panel.lastError(), -EINVAL);
    QCOMPARE(bus->writeCount, writesBeforeInvalid);
}

void R9D07GuiTest::arrowLakeVoltageRoutingAndEnvDialogSuppression() {
    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    panel.setConfirmHook([](const QString &, const QString &) { return true; });
    panel.setGeneration(R9D07IntelCtlPanel::Generation::ArrowLakeCtl3);

    auto *domCombo = panel.findChild<QComboBox *>(QStringLiteral("d07VoltageDomainCombo"));
    auto *modeCombo = panel.findChild<QComboBox *>(QStringLiteral("d07VoltageModeCombo"));
    auto *mvEdit = panel.findChild<QLineEdit *>(QStringLiteral("d07VoltageMvEdit"));
    QVERIFY(domCombo && modeCombo && mvEdit);

    // R10-D0708-10: ARL Offset routes through IntelCtl3Controller (0x80000010/11, NEVER NVL 0x80000033!)
    domCombo->setCurrentIndex(0);
    modeCombo->setCurrentIndex(2); // Offset
    mvEdit->setText(QStringLiteral("-25"));
    QVERIFY(panel.applyVoltage());
    QVERIFY(bus->sawOcmbCmd(0x80000011u));
    QVERIFY(!bus->sawOcmbCmd(0x80000033u));

    // W-03: OCTOOL_SUPPRESS_DIALOGS env var suppresses all 5 QFileDialog sites even when suppressDialogs_==false!
    panel.setSuppressDialogs(false);
    const QByteArray prevEnv = qgetenv("OCTOOL_SUPPRESS_DIALOGS");
    qputenv("OCTOOL_SUPPRESS_DIALOGS", "1");
    QVERIFY(!panel.saveProfileToPath(QString()));
    QCOMPARE(panel.lastError(), -EINVAL);
    QVERIFY(!panel.loadProfileFromPath(QString(), false));
    QCOMPARE(panel.lastError(), -EINVAL);
    QVERIFY(!panel.loadOfflineCaptureFromFile(QString()));
    QCOMPARE(panel.lastError(), -EINVAL);
    if (prevEnv.isEmpty()) qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
    else qputenv("OCTOOL_SUPPRESS_DIALOGS", prevEnv);
    panel.setSuppressDialogs(true);
}

void R9D07GuiTest::profileSaveLoadFormatsAndQ18Guard() {
    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());

    auto *fmtCombo = panel.findChild<QComboBox *>(QStringLiteral("d07ProfileFormatCombo"));
    auto *nguSpin = panel.findChild<QSpinBox *>(QStringLiteral("d07ProfNguSpin"));
    QVERIFY(fmtCombo && nguSpin);

    // 1. NVL Binary .pro (6386 bytes exact) offline save + load (0 HW writes)
    fmtCombo->setCurrentIndex(static_cast<int>(R9D07IntelCtlPanel::ProfileFormat::NvlBinaryPro));
    nguSpin->setValue(37);
    const QString nvlPath = tmpDir.filePath(QStringLiteral("nvl.pro"));
    QVERIFY(panel.saveProfileToPath(nvlPath));
    QCOMPARE(QFile(nvlPath).size(), static_cast<qint64>(kIntelCtl6ProfileBytes));

    nguSpin->setValue(10);
    QVERIFY(panel.loadProfileFromPath(nvlPath, false));
    QCOMPARE(nguSpin->value(), 37);
    QCOMPARE(bus->writeCount, 0u);

    // 2. Q18 oversized NVL .pro (6387 bytes) rejected cleanly with 0 HW writes!
    const QString badNvlPath = tmpDir.filePath(QStringLiteral("nvl_oversized.pro"));
    {
        QFile f(badNvlPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QByteArray oversized(static_cast<int>(kIntelCtl6ProfileBytes) + 1, '\0');
        QCOMPARE(f.write(oversized), static_cast<qint64>(oversized.size()));
        f.close();
    }
    QVERIFY(!panel.loadProfileFromPath(badNvlPath, true));
    QCOMPARE(panel.lastError(), -EINVAL);
    QCOMPARE(bus->writeCount, 0u);

    // 3. GNR-SP Binary .pro (1962 bytes exact) + Q18 oversized guard
    fmtCombo->setCurrentIndex(static_cast<int>(R9D07IntelCtlPanel::ProfileFormat::GnrBinaryPro));
    const QString gnrPath = tmpDir.filePath(QStringLiteral("gnr.pro"));
    QVERIFY(panel.saveProfileToPath(gnrPath));
    QCOMPARE(QFile(gnrPath).size(), static_cast<qint64>(kIntelCtl5ProfileBytes));
    QVERIFY(panel.loadProfileFromPath(gnrPath, false));

    // 4. ARL CSV .pro, HEDT CSV .pro, and Portable JSON round-trip
    fmtCombo->setCurrentIndex(static_cast<int>(R9D07IntelCtlPanel::ProfileFormat::ArlCsvPro));
    const QString arlPath = tmpDir.filePath(QStringLiteral("arl.pro"));
    QVERIFY(panel.saveProfileToPath(arlPath));
    QVERIFY(panel.loadProfileFromPath(arlPath, false));

    fmtCombo->setCurrentIndex(static_cast<int>(R9D07IntelCtlPanel::ProfileFormat::HedtCsvPro));
    const QString hedtPath = tmpDir.filePath(QStringLiteral("hedt.pro"));
    QVERIFY(panel.saveProfileToPath(hedtPath));
    QVERIFY(panel.loadProfileFromPath(hedtPath, false));

    fmtCombo->setCurrentIndex(static_cast<int>(R9D07IntelCtlPanel::ProfileFormat::PortableJson));
    const QString jsonPath = tmpDir.filePath(QStringLiteral("d07_profile.json"));
    QVERIFY(panel.saveProfileToPath(jsonPath));
    QVERIFY(panel.loadProfileFromPath(jsonPath, false));
    QCOMPARE(bus->writeCount, 0u);

    // 5. Live confirmed NVL profile load applies hardware writes
    fmtCombo->setCurrentIndex(static_cast<int>(R9D07IntelCtlPanel::ProfileFormat::NvlBinaryPro));
    QVERIFY(panel.loadProfileFromPath(nvlPath, true));
    QVERIFY(bus->writeCount > 0u);
    QVERIFY(bus->sawMsrWrite(0x1adu));
}

void R9D07GuiTest::w790W890Z790GapsOfflineCaptureAndExport() {
    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    // Seed PCI host bridge for Z790 timings_adl
    bus->pciMap[MockD07Bus::pciKey(0u, 0u, 0u, 0x00u)] = 0x46608086u;
    bus->pciMap[MockD07Bus::pciKey(0u, 0u, 0u, 0x48u)] = 0xfed10001u;
    bus->memMap[0xfed10000ULL + 0xe020ULL] = 0x00000040ULL; // Bank 0 active RTL

    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    panel.setConfirmHook([](const QString &, const QString &) { return true; });

    auto *gapsTable = panel.findChild<QTableWidget *>(QStringLiteral("d07GapsTable"));
    auto *w790Mv = panel.findChild<QLineEdit *>(QStringLiteral("d07W790MvEdit"));
    auto *z790DomCombo = panel.findChild<QComboBox *>(QStringLiteral("d07Z790Domain2Combo"));
    auto *z790AuxEdit = panel.findChild<QLineEdit *>(QStringLiteral("d07Z790Domain2AuxEdit"));
    QVERIFY(gapsTable && w790Mv && z790DomCombo && z790AuxEdit);

    // 1. W790 EC encode (safe + polarity-flip hazard), live refresh & live apply
    w790Mv->setText(QStringLiteral("850"));
    QVERIFY(panel.encodeW790Rail());
    w790Mv->setText(QStringLiteral("2200")); // >= 2100 polarity flip rejected in Safe mode
    QVERIFY(!panel.encodeW790Rail());
    w790Mv->setText(QStringLiteral("850"));
    QVERIFY(panel.refreshW790Live());
    QCOMPARE(gapsTable->rowCount(), 16);
    QVERIFY(panel.applyW790FirstLive());
    QCOMPARE(ec->stopCount, ec->startCount);

    // 2. W890 EC encode, hidden-clock audit (0 bus ops), refresh, apply & DisOCP
    QVERIFY(panel.encodeW890Rail());
    const unsigned readsBeforeHidden = bus->readCount;
    QVERIFY(panel.auditW890HiddenClocks());
    QCOMPARE(bus->readCount, readsBeforeHidden);
    QVERIFY(panel.refreshW890Live());
    QCOMPARE(gapsTable->rowCount(), 19);
    QVERIFY(panel.applyW890PrimaryLive());
    QVERIFY(panel.applyW890DisOcpLive());
    QCOMPARE(ec->stopCount, ec->startCount);

    // 3. Z790 timings_adl (109 rows), boundary audit, domain_2 aux visibility (idx 5 ONLY!) & write
    QVERIFY(panel.readZ790TimingsLive());
    QCOMPARE(gapsTable->rowCount(), 109);
    QVERIFY(panel.auditZ790Boundary());
    z790DomCombo->setCurrentIndex(0);
    QVERIFY(z790AuxEdit->isHidden());
    z790DomCombo->setCurrentIndex(5);
    QVERIFY(!z790AuxEdit->isHidden());
    z790DomCombo->setCurrentIndex(0);
    QVERIFY(panel.applyZ790Domain2Live());

    // 4. 117-item Intel partial catalog
    QVERIFY(panel.showIntelPartialCatalog());
    QCOMPARE(gapsTable->rowCount(), 117);

    // 5. Offline capture JSON decode (intel_ctl6 capture: schema=1, pci_vendor=0x8086=32902)
    const QString capJson = QStringLiteral(
        "{"
        "\"schema\":1,"
        "\"board\":\"nvl\","
        "\"action\":\"intel_ctl6\","
        "\"pci_vendor\":32902,"
        "\"inputs\":{\"mode\":\"safe\",\"core0_ratio\":\"54.5\"}"
        "}");
    QVERIFY(panel.loadOfflineCaptureJson(capJson));
    QCOMPARE(QString::fromStdString(panel.lastOfflineCaptureResult().panel), QStringLiteral("intel_ctl6"));
    QVERIFY(gapsTable->rowCount() >= 3);

    // 6. Export snapshot JSON & table CSV
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString snapPath = tmpDir.filePath(QStringLiteral("d07_snapshot.json"));
    const QString csvPath = tmpDir.filePath(QStringLiteral("d07_table.csv"));
    QVERIFY(panel.exportCurrentViewJson(snapPath));
    QVERIFY(panel.exportCurrentViewCsv(csvPath));

    QFile snapFile(snapPath);
    QVERIFY(snapFile.open(QIODevice::ReadOnly));
    const QJsonDocument snapDoc = QJsonDocument::fromJson(snapFile.readAll());
    QVERIFY(snapDoc.isObject());
    QCOMPARE(snapDoc.object().value(QStringLiteral("cli_command")).toString(), QStringLiteral("r9-intel-ctl"));
    QCOMPARE(snapDoc.object().value(QStringLiteral("gui_object_name")).toString(), QStringLiteral("r9D07IntelCtlPanel"));
}

void R9D07GuiTest::amdHostRefusalGuardsAllLiveActions() {
    auto bus = std::make_shared<MockD07Bus>();
    bus->cpuidVendor = "AuthenticAMD";
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    // 1. Constructor performs ZERO hardware / CPUID I/O on AuthenticAMD!
    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    QCOMPARE(bus->readCount, 0u);
    QCOMPARE(bus->nonCpuidReadCount, 0u);
    QCOMPARE(bus->writeCount, 0u);
    QCOMPARE(ec->readCount, 0u);
    QCOMPARE(ec->writeCount, 0u);
    QCOMPARE(ec->stopCount, 0u);
    QCOMPARE(smbus->readCount, 0u);
    QCOMPARE(smbus->writeCount, 0u);
    QCOMPARE(sysfs->listCount, 0u);
    QCOMPARE(sysfs->writeCount, 0u);

    // 2. Cancelled confirmation dialog returns -ECANCELED with ZERO CPUID and ZERO HW I/O!
    panel.setConfirmHook([](const QString &, const QString &) { return false; });
    QVERIFY(!panel.applyVoltage());
    QCOMPARE(panel.lastError(), -ECANCELED);
    QCOMPARE(bus->readCount, 0u);
    QCOMPARE(bus->nonCpuidReadCount, 0u);
    QCOMPARE(bus->writeCount, 0u);

    // 3. Offline operations STILL succeed on AuthenticAMD with ZERO hardware ops!
    QTemporaryDir tmpDir;
    QVERIFY(tmpDir.isValid());
    const QString nvlProPath = tmpDir.filePath(QStringLiteral("amd_offline_nvl.pro"));
    QVERIFY(panel.runLaunchAudit());
    QVERIFY(panel.computeNvlLvrTarget());
    QVERIFY(panel.rebuildGnrVidTable());
    QVERIFY(panel.encodeW790Rail());
    QVERIFY(panel.auditW890HiddenClocks());
    QVERIFY(panel.showIntelPartialCatalog());
    QVERIFY(panel.saveProfileToPath(nvlProPath));
    QVERIFY(panel.loadProfileFromPath(nvlProPath, false));
    QCOMPARE(bus->readCount, 0u);
    QCOMPARE(bus->nonCpuidReadCount, 0u);
    QCOMPARE(bus->writeCount, 0u);

    // 4. All 23 live actions refuse with -ENODEV, AuthenticAMD banner, and ZERO MSR/MMIO/PCI/EC/SMBus/Sysfs ops!
    panel.setConfirmHook([](const QString &, const QString &) { return true; });
    panel.setPlatformInfo(QStringLiteral("Generic Board"), QStringLiteral("Intel Xeon 6980P"));

    const auto verifyRefused = [&](bool ok, const char *label) {
        QVERIFY2(!ok, label);
        QVERIFY2(panel.lastStatusWasError(), label);
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY2(panel.statusText().contains(QStringLiteral("AuthenticAMD")), label);
        QVERIFY2(panel.statusText().contains(QStringLiteral("Intel-only")), label);
    };

    verifyRefused(panel.refreshNvlStatus(), "refreshNvlStatus");
    verifyRefused(panel.applyVoltage(), "applyVoltage");
    verifyRefused(panel.applyRatios(), "applyRatios");
    verifyRefused(panel.applySynchAllP(), "applySynchAllP");
    verifyRefused(panel.applySynchAllE(), "applySynchAllE");
    verifyRefused(panel.applyRingRatio(), "applyRingRatio");
    verifyRefused(panel.applySpecificCores(), "applySpecificCores");
    verifyRefused(panel.applyFabric(), "applyFabric");
    verifyRefused(panel.applyNpu(), "applyNpu");
    verifyRefused(panel.applyNgu(), "applyNgu");
    verifyRefused(panel.applyGt(), "applyGt");
    verifyRefused(panel.applyMemss(), "applyMemss");
    verifyRefused(panel.applyBclk(), "applyBclk");
    verifyRefused(panel.applyDomain2Setting(), "applyDomain2Setting");
    verifyRefused(panel.applyWaterPreset(), "applyWaterPreset");
    verifyRefused(panel.loadProfileFromPath(nvlProPath, true), "loadProfileFromPath(live)");
    verifyRefused(panel.refreshW790Live(), "refreshW790Live");
    verifyRefused(panel.applyW790FirstLive(), "applyW790FirstLive");
    verifyRefused(panel.refreshW890Live(), "refreshW890Live");
    verifyRefused(panel.applyW890PrimaryLive(), "applyW890PrimaryLive");
    verifyRefused(panel.applyW890DisOcpLive(), "applyW890DisOcpLive");
    verifyRefused(panel.readZ790TimingsLive(), "readZ790TimingsLive");
    verifyRefused(panel.applyZ790Domain2Live(), "applyZ790Domain2Live");

    // Only CPUID probes occurred; ZERO MSR/MMIO/PCI/IO/EC/SMBus/Sysfs ops!
    QVERIFY(bus->readCount >= 23u);
    QCOMPARE(bus->nonCpuidReadCount, 0u);
    QCOMPARE(bus->writeCount, 0u);
    QCOMPARE(ec->readCount, 0u);
    QCOMPARE(ec->writeCount, 0u);
    QCOMPARE(ec->stopCount, 0u);
    QCOMPARE(ec->startCount, 0u);
    QCOMPARE(smbus->readCount, 0u);
    QCOMPARE(smbus->writeCount, 0u);
    QCOMPARE(sysfs->listCount, 0u);
    QCOMPARE(sysfs->writeCount, 0u);
}

void R9D07GuiTest::sprWsGuardsAndW790OptionalMcVccd() {
    auto bus = std::make_shared<MockD07Bus>();
    auto ec = std::make_shared<MockD07Ec>();
    auto smbus = std::make_shared<MockD07Smbus>();
    auto sysfs = std::make_shared<MockD07Sysfs>();

    bus->cpuidVendor = "GenuineIntel";
    bus->cpuidMaxLeaf = 0x20u;
    bus->cpuidLeaf1Eax = 0x000806F8u; // SPR-WS 06_8F
    bus->cpuidExtra[std::make_pair(0x1Fu, 0u)] = {{0u, 1u, (1u << 8), 0u}};
    bus->cpuidExtra[std::make_pair(0x1Fu, 1u)] = {{0u, 26u, (2u << 8), 0u}};
    bus->cpuidExtra[std::make_pair(0x1Fu, 2u)] = {{0u, 0u, 0u, 0u}};
    bus->pciMap[MockD07Bus::pciKey(0u, 0u, 0u, 0x00u)] = 0x09a28086u;
    sysfs->devices.push_back(MockPciSysfsDevice("0000:fe:00.1", "0x8086", "0x3251", false, false, true));
    sysfs->devices.push_back(MockPciSysfsDevice("0000:ff:1e.0", "0x8086", "0x3258", false, false, true));

    // 1. ZERO constructor I/O on SPR-WS
    R9D07IntelCtlPanel panel(makeMockContext(bus, ec, smbus, sysfs));
    QCOMPARE(bus->readCount, 0u);
    QCOMPARE(bus->writeCount, 0u);

    // 2. Live host probe button disambiguates SPR-WS (06_8F + 0x09a2) -> intel_ctl2, 26 cores, hedt_id=0
    auto *probeBtn = panel.findChild<QPushButton *>(QStringLiteral("d07ProbeLiveAuditBtn"));
    auto *gnrCheck = panel.findChild<QCheckBox *>(QStringLiteral("d07AuditGnrCheck"));
    auto *coresSpin = panel.findChild<QSpinBox *>(QStringLiteral("d07AuditCoreCountSpin"));
    auto *hedtSpin = panel.findChild<QSpinBox *>(QStringLiteral("d07AuditHedtIdSpin"));
    QVERIFY(probeBtn && gnrCheck && coresSpin && hedtSpin);
    probeBtn->click();
    QVERIFY(!gnrCheck->isChecked());
    QCOMPARE(coresSpin->value(), 26);
    QCOMPARE(hedtSpin->value(), 0);
    QCOMPARE(QString::fromStdString(panel.lastLaunchDecision().targetClass), QStringLiteral("intel_ctl2"));

    // 3. Intel gen guards block refreshNvlStatus, live VID table, and readZ790TimingsLive with -ENODEV & 0 non-CPUID ops!
    bus->nonCpuidReadCount = 0u;
    bus->writeCount = 0u;
    QVERIFY(!panel.refreshNvlStatus());
    QCOMPARE(panel.lastError(), -ENODEV);
    QCOMPARE(bus->nonCpuidReadCount, 0u);
    QCOMPARE(bus->writeCount, 0u);

    auto *liveVidBtn = panel.findChild<QPushButton *>(QStringLiteral("d07LiveVidTableBtn"));
    QVERIFY(liveVidBtn != nullptr);
    liveVidBtn->click();
    QVERIFY(panel.lastStatusWasError());
    QCOMPARE(panel.lastError(), -ENODEV);
    QCOMPARE(bus->nonCpuidReadCount, 0u);

    QVERIFY(!panel.readZ790TimingsLive());
    QCOMPARE(panel.lastError(), -ENODEV);
    QCOMPARE(bus->nonCpuidReadCount, 0u);

    // Offline LVR target and offline VID table remain ungated on SPR-WS
    QVERIFY(panel.computeNvlLvrTarget());
    QVERIFY(panel.rebuildGnrVidTable());

    // 4. W790 refresh with optional 0xc4 == Miss succeeds with 16 rows, row 4 == N/A, 0 writes to 0xc4!
    auto *gapsTable = panel.findChild<QTableWidget *>(QStringLiteral("d07GapsTable"));
    QVERIFY(gapsTable != nullptr);
    smbus->probeOverrides[0xc4u] = R8BusProbeStatus::Miss;
    QVERIFY(panel.refreshW790Live());
    QCOMPARE(gapsTable->rowCount(), 16);
    QCOMPARE(gapsTable->item(4, 1)->text(), QStringLiteral("MC_VCCD"));
    QCOMPARE(gapsTable->item(4, 2)->text(), QStringLiteral("N/A"));
    QVERIFY(panel.statusText().contains(QStringLiteral("MC_VCCD N/A")));
    QCOMPARE(smbus->writtenAddrs.count(0xc4u), static_cast<std::size_t>(0u));
    QCOMPARE(ec->stopCount, ec->startCount);

    // 5. W790 refresh with 0xc4 == BusError fails closed with -EIO
    smbus->probeOverrides[0xc4u] = R8BusProbeStatus::BusError;
    QVERIFY(!panel.refreshW790Live());
    QCOMPARE(panel.lastError(), -EIO);
}

QTEST_MAIN(R9D07GuiTest)
#include "r9_d07_gui_test.moc"
