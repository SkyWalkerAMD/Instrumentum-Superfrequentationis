// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d03_rw_debug_widget.h"

#include "core/r8_route_actions.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest/QtTest>

#include <cerrno>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

class VirtualClock final : public R8Clock {
public:
    std::uint64_t now = 0u;
    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        now += us;
        return 0;
    }
};

class MockLowLevelBus final : public R8LowLevelBus {
public:
    struct WriteRecord {
        std::string space;
        std::uint64_t addr;
        int width;
        std::uint64_t value;
    };

    std::shared_ptr<VirtualClock> clk;
    std::map<std::uint64_t, std::uint64_t> msrRegs;
    std::map<std::uint16_t, std::uint32_t> ioRegs;
    std::map<std::uint64_t, std::uint32_t> pciRegs;
    std::map<std::uint64_t, std::uint64_t> memRegs;

    std::uint32_t ocmbRespData = 0x12345678u;
    std::uint8_t ocmbCompletion = 0x00u;
    std::uint32_t biosMbRespData = 0xCAFEBABEu;
    std::uint8_t biosMbCompletion = 0x00u;
    std::uint32_t lastOcmbEdxWritten = 0u;
    std::uint32_t lastOcmbEaxWritten = 0u;
    std::uint32_t lastBiosIfaceWritten = 0u;
    std::uint32_t lastBiosDataWritten = 0u;
    unsigned lastBiosBus = 0u;
    unsigned lastBiosDev = 0u;
    unsigned lastBiosFn = 0u;
    bool sprBiosMbKeepBusy = false;

    unsigned totalCalls = 0u;
    unsigned ioReadCalls = 0u;
    unsigned pciReadCalls = 0u;
    unsigned msrReadCalls = 0u;
    unsigned cpuidCalls = 0u;
    unsigned hwCalls = 0u;
    bool mockAmdCpu = false;
    bool mockIntelCpu = false;
    std::vector<WriteRecord> writes;

    MockLowLevelBus() : clk(new VirtualClock()) {}

    static std::uint64_t msrKey(unsigned cpu, std::uint32_t reg) {
        return (static_cast<std::uint64_t>(cpu) << 32u) | reg;
    }

    static std::uint64_t pciKey(unsigned bus, unsigned dev, unsigned fn, std::uint16_t off) {
        return (static_cast<std::uint64_t>(bus & 0xFFu) << 32u) |
               (static_cast<std::uint64_t>(dev & 0x1Fu) << 24u) |
               (static_cast<std::uint64_t>(fn & 0x07u) << 16u) |
               static_cast<std::uint64_t>(off);
    }

    int checkpoint() const override { return 0; }

    int ioRead(std::uint16_t port, int width, std::uint32_t &out) override {
        ++totalCalls;
        ++hwCalls;
        ++ioReadCalls;
        const auto it = ioRegs.find(port);
        out = (it != ioRegs.end()) ? it->second : 0u;
        if (width == 1) out &= 0xFFu;
        else if (width == 2) out &= 0xFFFFu;
        return 0;
    }

    int ioWrite(std::uint16_t port, int width, std::uint32_t value) override {
        ++totalCalls;
        ++hwCalls;
        if (width == 1) value &= 0xFFu;
        else if (width == 2) value &= 0xFFFFu;
        ioRegs[port] = value;
        WriteRecord rec;
        rec.space = "io";
        rec.addr = port;
        rec.width = width;
        rec.value = value;
        writes.push_back(rec);
        return 0;
    }

    int ecRead(std::uint8_t, std::uint8_t &out) override {
        ++totalCalls;
        ++hwCalls;
        out = 0u;
        return 0;
    }

    int ecWrite(std::uint8_t, std::uint8_t) override {
        ++totalCalls;
        ++hwCalls;
        return 0;
    }

    int memRead(std::uint64_t phys, int width, std::uint64_t &out) override {
        ++totalCalls;
        ++hwCalls;
        const auto it = memRegs.find(phys);
        out = (it != memRegs.end()) ? it->second : 0u;
        if (width == 1) out &= 0xFFu;
        else if (width == 2) out &= 0xFFFFu;
        else if (width == 4) out &= 0xFFFFFFFFu;
        return 0;
    }

    int memWrite(std::uint64_t phys, int width, std::uint64_t value) override {
        ++totalCalls;
        ++hwCalls;
        if (width == 1) value &= 0xFFu;
        else if (width == 2) value &= 0xFFFFu;
        else if (width == 4) value &= 0xFFFFFFFFu;
        memRegs[phys] = value;
        WriteRecord rec;
        rec.space = "mem";
        rec.addr = phys;
        rec.width = width;
        rec.value = value;
        writes.push_back(rec);
        return 0;
    }

    int pciRead(unsigned bus, unsigned dev, unsigned fn,
                std::uint16_t off, int width, std::uint32_t &out) override {
        ++totalCalls;
        ++hwCalls;
        ++pciReadCalls;
        const auto it = pciRegs.find(pciKey(bus, dev, fn, off));
        out = (it != pciRegs.end()) ? it->second : 0u;
        if (width == 1) out &= 0xFFu;
        else if (width == 2) out &= 0xFFFFu;
        return 0;
    }

    int pciWrite(unsigned bus, unsigned dev, unsigned fn,
                 std::uint16_t off, int width, std::uint32_t value) override {
        ++totalCalls;
        ++hwCalls;
        if (width == 1) value &= 0xFFu;
        else if (width == 2) value &= 0xFFFFu;
        pciRegs[pciKey(bus, dev, fn, off)] = value;
        WriteRecord rec;
        rec.space = "pci";
        rec.addr = pciKey(bus, dev, fn, off);
        rec.width = width;
        rec.value = value;
        writes.push_back(rec);

        // Emulate GNR-SP Punit PCIe BIOS Mailbox (0x190 data, 0x194 interface)
        // and SPR PCU CR1 PCI BIOS Mailbox (0x8C data, 0x90 interface).
        if (off == 0x190u || off == 0x8Cu) {
            lastBiosDataWritten = value;
            lastBiosBus = bus;
            lastBiosDev = dev;
            lastBiosFn = fn;
        } else if (off == 0x194u) {
            lastBiosIfaceWritten = value;
            lastBiosBus = bus;
            lastBiosDev = dev;
            lastBiosFn = fn;
            pciRegs[pciKey(bus, dev, fn, 0x194u)] = biosMbCompletion; // Clear RUN_BUSY
            pciRegs[pciKey(bus, dev, fn, 0x190u)] = biosMbRespData;
        } else if (off == 0x90u) {
            lastBiosIfaceWritten = value;
            lastBiosBus = bus;
            lastBiosDev = dev;
            lastBiosFn = fn;
            if (sprBiosMbKeepBusy) {
                pciRegs[pciKey(bus, dev, fn, 0x90u)] = 0x80000000u | biosMbCompletion;
            } else {
                pciRegs[pciKey(bus, dev, fn, 0x90u)] = biosMbCompletion;
                pciRegs[pciKey(bus, dev, fn, 0x8Cu)] = biosMbRespData;
            }
        }
        return 0;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        ++totalCalls;
        ++hwCalls;
        ++msrReadCalls;
        const auto it = msrRegs.find(msrKey(cpu, reg));
        out = (it != msrRegs.end()) ? it->second : 0u;
        return 0;
    }

    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        ++totalCalls;
        ++hwCalls;
        msrRegs[msrKey(cpu, reg)] = value;
        WriteRecord rec;
        rec.space = "msr";
        rec.addr = msrKey(cpu, reg);
        rec.width = 8;
        rec.value = value;
        writes.push_back(rec);

        // Emulate OC Mailbox (MSR 0x150) & BIOS Mailbox (MSR 0x607 / 0x608)
        if (reg == 0x150u) {
            lastOcmbEaxWritten = static_cast<std::uint32_t>(value & 0xFFFFFFFFu);
            lastOcmbEdxWritten = static_cast<std::uint32_t>((value >> 32u) & 0xFFFFFFFFu);
            msrRegs[msrKey(cpu, 0x150u)] =
                (static_cast<std::uint64_t>(ocmbCompletion) << 32u) | ocmbRespData;
        } else if (reg == 0x608u) {
            lastBiosDataWritten = static_cast<std::uint32_t>(value & 0xFFFFFFFFu);
        } else if (reg == 0x607u) {
            lastBiosIfaceWritten = static_cast<std::uint32_t>(value & 0xFFFFFFFFu);
            msrRegs[msrKey(cpu, 0x607u)] = biosMbCompletion; // Clear RUN_BUSY
            msrRegs[msrKey(cpu, 0x608u)] = biosMbRespData;
        }
        return 0;
    }

    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        ++totalCalls;
        ++cpuidCalls;
        CpuIdReply r;
        r.error = 0;
        if (leaf == 0u) {
            if (mockAmdCpu) {
                r.words[0] = 0x10u;
                r.words[1] = 0x68747541u; // "Auth"
                r.words[3] = 0x69746e65u; // "enti"
                r.words[2] = 0x444d4163u; // "cAMD"
            } else if (mockIntelCpu) {
                r.words[0] = 0x20u;
                r.words[1] = 0x756e6547u; // "Genu"
                r.words[3] = 0x49656e69u; // "ineI"
                r.words[2] = 0x6c65746eu; // "ntel"
            }
        }
        return r;
    }

    R8Clock &clock() override { return *clk; }
};

class MockEcTransport final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    unsigned stopCalls = 0u;
    unsigned startCalls = 0u;
    unsigned readCalls = 0u;
    unsigned writeCalls = 0u;

    static std::uint16_t key(std::uint8_t bank, std::uint8_t offset) {
        return static_cast<std::uint16_t>((static_cast<unsigned>(bank) << 8u) | offset);
    }

    int readEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t &out) override {
        ++readCalls;
        const auto it = ram.find(key(bank, offset));
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }

    int writeEcRamByte(std::uint8_t bank, std::uint8_t offset, std::uint8_t value) override {
        ++writeCalls;
        ram[key(bank, offset)] = value;
        return 0;
    }

    int readEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t &out) override {
        std::uint8_t lo = 0u, hi = 0u;
        int rc = readEcRamByte(bank, offset, lo);
        if (rc == 0) rc = readEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u), hi);
        out = static_cast<std::uint16_t>(lo | (static_cast<std::uint16_t>(hi) << 8u));
        return rc;
    }

    int writeEcRamWord(std::uint8_t bank, std::uint8_t offset, std::uint16_t value) override {
        int rc = writeEcRamByte(bank, offset, static_cast<std::uint8_t>(value & 0xFFu));
        if (rc == 0) {
            rc = writeEcRamByte(bank, static_cast<std::uint8_t>(offset + 1u),
                                static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
        }
        return rc;
    }

    int stopEc() override { ++stopCalls; return 0; }
    int startEc() override { ++startCalls; return 0; }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *, std::size_t) override { return -ENOSYS; }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override { return -ENOSYS; }
};

class MockPciSysfsTransport final : public R8SysfsTransport {
public:
    std::vector<MockPciSysfsDevice> devices;
    int listErr = 0;
    unsigned listCalls = 0u;

    int listPciDevices(std::vector<MockPciSysfsDevice> &out) override {
        ++listCalls;
        out.clear();
        if (listErr != 0) return listErr;
        out = devices;
        return 0;
    }

    int writeSysfs(const std::string &, const std::string &) override {
        return -EPERM;
    }
};

R9PanelLiveContext makeMockContext(const std::shared_ptr<MockLowLevelBus> &bus,
                                   const std::shared_ptr<MockEcTransport> &ec = std::shared_ptr<MockEcTransport>(),
                                   const std::shared_ptr<MockPciSysfsTransport> &pciSysfs = std::shared_ptr<MockPciSysfsTransport>()) {
    R9PanelLiveContext ctx;
    ctx.suppressDialogs = true;
    ctx.initialCpu = 0u;
    if (bus) {
        ctx.transports = makeR9LiveTransportBundleFromBus(bus, R9LiveTransportConfig(), bus->clk);
    }
    if (ec) {
        ctx.transports.ec = ec;
    }
    if (pciSysfs) {
        ctx.transports.pciSysfs = pciSysfs;
    }
    return ctx;
}

} // namespace

class R9D03GuiTest : public QObject {
    Q_OBJECT
private slots:
    void constructorZeroIoAndCatalogParity() {
        auto bus = std::make_shared<MockLowLevelBus>();
        auto ec = std::make_shared<MockEcTransport>();
        R9PanelLiveContext ctx = makeMockContext(bus, ec);

        R9D03RwDebugPanel panel(ctx);

        // Exact parity catalog alignment
        const R9ParityEntry *entry = findR9ParityByFeatureId("r9.d03.rw_debug");
        QVERIFY(entry != nullptr);
        QCOMPARE(panel.objectName(), QString::fromStdString(entry->guiObjectName));
        QCOMPARE(panel.objectName(), QStringLiteral("r9D03RwDebugPanel"));
        QCOMPARE(QString::fromStdString(entry->cliCommand), QStringLiteral("r9-rw-debug"));
        QCOMPARE(static_cast<int>(entry->cliSubcommands.size()), 14);

        // Zero hardware/timer I/O in constructor
        QCOMPARE(bus->totalCalls, 0u);
        QCOMPARE(ec->readCalls, 0u);
        QCOMPARE(ec->writeCalls, 0u);
        QCOMPARE(ec->stopCalls, 0u);
        QVERIFY(!panel.isPollingEnabled());
        QVERIFY(panel.pollTimer() != nullptr && !panel.pollTimer()->isActive());
        QVERIFY(panel.tabWidget() != nullptr);
        QCOMPARE(panel.tabWidget()->count(), 8);
    }

    void msrReadWriteAndConfirmGate() {
        auto bus = std::make_shared<MockLowLevelBus>();
        bus->msrRegs[MockLowLevelBus::msrKey(0u, 0x1A0u)] = 0x0000001122334455ULL;
        bus->msrRegs[MockLowLevelBus::msrKey(2u, 0x1A0u)] = 0x000000AABBCCDDEEULL;

        R9D03RwDebugPanel panel(makeMockContext(bus));
        panel.setPhysicalCores(std::vector<unsigned>{0u, 2u});

        panel.findChild<QLineEdit *>("r9D03MsrAddrEdit")->setText("1A0");
        panel.findChild<QComboBox *>("r9D03MsrCoreCombo")->setCurrentIndex(0); // All
        panel.findChild<QPushButton *>("r9D03MsrReadBtn")->click();

        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.findChild<QLineEdit *>("r9D03MsrEdxEdit")->text(), QStringLiteral("00000011"));
        QCOMPARE(panel.findChild<QLineEdit *>("r9D03MsrEaxEdit")->text(), QStringLiteral("22334455"));
        const QString msrText = panel.findChild<QPlainTextEdit *>("r9D03MsrOutput")->toPlainText();
        QVERIFY(msrText.contains("000000AA") && msrText.contains("BBCCDDEE"));

        // Confirm cancel -> ZERO writes
        int confirmCalls = 0;
        panel.setConfirmHook([&](const QString &, const QString &) {
            ++confirmCalls;
            return false;
        });
        panel.findChild<QLineEdit *>("r9D03MsrEdxEdit")->setText("11223344");
        panel.findChild<QLineEdit *>("r9D03MsrEaxEdit")->setText("55667788");
        panel.findChild<QPushButton *>("r9D03MsrWriteBtn")->click();
        QCOMPARE(confirmCalls, 1);
        QCOMPARE(panel.lastError(), -ECANCELED);
        QVERIFY(bus->writes.empty());

        // Invalid hex rejected BEFORE confirmation dialog
        panel.findChild<QLineEdit *>("r9D03MsrEaxEdit")->setText("ZZZZ");
        panel.findChild<QPushButton *>("r9D03MsrWriteBtn")->click();
        QCOMPARE(confirmCalls, 1);
        QCOMPARE(panel.lastError(), -EINVAL);
        QVERIFY(bus->writes.empty());

        // Confirm accept -> writes exact 64-bit value to selected core 1 (logical CPU 2)
        panel.setConfirmHook([&](const QString &, const QString &) {
            ++confirmCalls;
            return true;
        });
        panel.findChild<QComboBox *>("r9D03MsrCoreCombo")->setCurrentIndex(2); // Core 1 -> CPU 2
        panel.findChild<QLineEdit *>("r9D03MsrEdxEdit")->setText("000000FF");
        panel.findChild<QLineEdit *>("r9D03MsrEaxEdit")->setText("12345678");
        panel.findChild<QPushButton *>("r9D03MsrWriteBtn")->click();
        QCOMPARE(confirmCalls, 2);
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(bus->msrRegs[MockLowLevelBus::msrKey(2u, 0x1A0u)],
                 static_cast<std::uint64_t>(0x000000FF12345678ULL));
        QCOMPARE(bus->msrRegs[MockLowLevelBus::msrKey(0u, 0x1A0u)],
                 static_cast<std::uint64_t>(0x0000001122334455ULL));
    }

    void ioPortReadWriteWidths124AndSafetyGuards() {
        auto bus = std::make_shared<MockLowLevelBus>();
        bus->ioRegs[0x0080u] = 0xABu;
        bus->ioRegs[0x0CF8u] = 0x80000010u;

        R9D03RwDebugPanel panel(makeMockContext(bus));
        auto *portEdit = panel.findChild<QLineEdit *>("r9D03IoPortEdit");
        auto *widthCombo = panel.findChild<QComboBox *>("r9D03IoWidthCombo");
        auto *valEdit = panel.findChild<QLineEdit *>("r9D03IoValueEdit");
        auto *readBtn = panel.findChild<QPushButton *>("r9D03IoReadBtn");
        auto *writeBtn = panel.findChild<QPushButton *>("r9D03IoWriteBtn");

        // 1B read (safe single-port default -> exactly 1 ioRead)
        portEdit->setText("80");
        widthCombo->setCurrentIndex(widthCombo->findData(1));
        readBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(valEdit->text(), QStringLiteral("AB"));
        QCOMPARE(bus->ioReadCalls, 1u);

        // 4B read at 0xCF8
        portEdit->setText("CF8");
        widthCombo->setCurrentIndex(widthCombo->findData(4));
        readBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(valEdit->text(), QStringLiteral("80000010"));

        // 4B boundary wraparound rejected at 0xFFFD
        portEdit->setText("FFFD");
        readBtn->click();
        QCOMPARE(panel.lastError(), -ERANGE);

        // Confirm cancel blocks 4B write
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        portEdit->setText("CF8");
        valEdit->setText("80000024");
        writeBtn->click();
        QCOMPARE(panel.lastError(), -ECANCELED);
        QCOMPARE(bus->ioRegs[0x0CF8u], static_cast<std::uint32_t>(0x80000010u));

        // Confirm accept executes 4B write + 2B write
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        writeBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(bus->ioRegs[0x0CF8u], static_cast<std::uint32_t>(0x80000024u));

        portEdit->setText("80");
        widthCombo->setCurrentIndex(widthCombo->findData(2));
        valEdit->setText("BEEF");
        writeBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(bus->ioRegs[0x0080u], static_cast<std::uint32_t>(0xBEEFu));
    }

    void pciReadWriteLegacyAndExtended4k() {
        auto bus = std::make_shared<MockLowLevelBus>();
        bus->pciRegs[MockLowLevelBus::pciKey(0u, 0x1Eu, 1u, 0x000u)] = 0x32588086u;
        bus->pciRegs[MockLowLevelBus::pciKey(0u, 0x1Eu, 1u, 0x200u)] = 0xDEADC0DEu;
        bus->pciRegs[MockLowLevelBus::pciKey(0u, 0x1Eu, 1u, 0xFFCu)] = 0x13572468u;

        R9D03RwDebugPanel panel(makeMockContext(bus));
        R84PciDeviceEntry dev;
        dev.bus = 0u;
        dev.device = 0x1Eu;
        dev.function = 1u;
        dev.vendorId = 0x8086u;
        dev.deviceId = 0x3258u;
        panel.setPciDevices(std::vector<R84PciDeviceEntry>(1u, dev));

        auto *offEdit = panel.findChild<QLineEdit *>("r9D03PciOffsetEdit");
        auto *valEdit = panel.findChild<QLineEdit *>("r9D03PciValueEdit");
        auto *extCheck = panel.findChild<QCheckBox *>("r9D03PciExtended4kCheck");
        auto *readBtn = panel.findChild<QPushButton *>("r9D03PciReadBtn");
        auto *writeBtn = panel.findChild<QPushButton *>("r9D03PciWriteBtn");

        // Legacy 0x00 read (256B window via R84RwPciController)
        offEdit->setText("00");
        readBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(valEdit->text(), QStringLiteral("32588086"));

        // Extended PCIe 4K offset 0xFFC read
        QVERIFY(extCheck->isChecked());
        offEdit->setText("FFC");
        readBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(valEdit->text(), QStringLiteral("13572468"));

        // Disabling Extended 4K rejects 0x200
        extCheck->setChecked(false);
        offEdit->setText("200");
        readBtn->click();
        QCOMPARE(panel.lastError(), -ERANGE);

        // Re-enable 4K, test write confirm cancel then accept at 0x200
        extCheck->setChecked(true);
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        valEdit->setText("55AA1122");
        writeBtn->click();
        QCOMPARE(panel.lastError(), -ECANCELED);
        QCOMPARE(bus->pciRegs[MockLowLevelBus::pciKey(0u, 0x1Eu, 1u, 0x200u)],
                 static_cast<std::uint32_t>(0xDEADC0DEu));

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        writeBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(bus->pciRegs[MockLowLevelBus::pciKey(0u, 0x1Eu, 1u, 0x200u)],
                 static_cast<std::uint32_t>(0x55AA1122u));
    }

    void memoryReadWriteAllWidthsAndPhysZeroGuard() {
        auto bus = std::make_shared<MockLowLevelBus>();
        bus->memRegs[0xFED10000ULL] = 0x11223344u;
        bus->memRegs[0x2000029B008ULL] = 0xDEADBEEFCAFEBABEULL;

        R9D03RwDebugPanel panel(makeMockContext(bus));
        auto *addrEdit = panel.findChild<QLineEdit *>("r9D03MemAddrEdit");
        auto *offEdit = panel.findChild<QLineEdit *>("r9D03MemOffsetEdit");
        auto *widthCombo = panel.findChild<QComboBox *>("r9D03MemWidthCombo");
        auto *valEdit = panel.findChild<QLineEdit *>("r9D03MemValueEdit");
        auto *readBtn = panel.findChild<QPushButton *>("r9D03MemReadBtn");
        auto *writeBtn = panel.findChild<QPushButton *>("r9D03MemWriteBtn");

        // Physical address 0x0 blocked by default for both read and write
        addrEdit->setText("0");
        offEdit->setText("0");
        readBtn->click();
        QCOMPARE(panel.lastError(), -EACCES);
        QCOMPARE(bus->totalCalls, 0u);

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        valEdit->setText("12345678");
        writeBtn->click();
        QCOMPARE(panel.lastError(), -EACCES);
        QVERIFY(bus->writes.empty());

        // 4B 256B window read at 0xFED10000
        addrEdit->setText("FED10000");
        offEdit->setText("0");
        widthCombo->setCurrentIndex(widthCombo->findData(4));
        readBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(valEdit->text(), QStringLiteral("11223344"));

        // 8B full 64-bit read & write at 0x2000029B000 + 0x8 (NO upper-32 truncation!)
        addrEdit->setText("2000029B000");
        offEdit->setText("8");
        widthCombo->setCurrentIndex(widthCombo->findData(8));
        readBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(valEdit->text(), QStringLiteral("DEADBEEFCAFEBABE"));

        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        valEdit->setText("0123456789ABCDEF");
        writeBtn->click();
        QCOMPARE(panel.lastError(), -ECANCELED);
        QCOMPARE(bus->memRegs[0x2000029B008ULL], static_cast<std::uint64_t>(0xDEADBEEFCAFEBABEULL));

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        writeBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(bus->memRegs[0x2000029B008ULL], static_cast<std::uint64_t>(0x0123456789ABCDEFULL));

        // 1B and 2B writes
        addrEdit->setText("FED10010");
        offEdit->setText("2");
        widthCombo->setCurrentIndex(widthCombo->findData(2));
        valEdit->setText("A55A");
        writeBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(bus->memRegs[0xFED10012ULL], static_cast<std::uint64_t>(0xA55AULL));

        widthCombo->setCurrentIndex(widthCombo->findData(1));
        offEdit->setText("3");
        valEdit->setText("7F");
        writeBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(bus->memRegs[0xFED10013ULL], static_cast<std::uint64_t>(0x7FULL));
    }

    void ecRamReadWriteArbitrationAndConfirmGate() {
        auto bus = std::make_shared<MockLowLevelBus>();
        auto ec = std::make_shared<MockEcTransport>();
        ec->ram[MockEcTransport::key(2u, 0x0Bu)] = 0x5Au;

        R9D03RwDebugPanel panel(makeMockContext(bus, ec));
        auto *bankEdit = panel.findChild<QLineEdit *>("r9D03EcBankEdit");
        auto *offEdit = panel.findChild<QLineEdit *>("r9D03EcOffsetEdit");
        auto *valEdit = panel.findChild<QLineEdit *>("r9D03EcValueEdit");
        auto *readBtn = panel.findChild<QPushButton *>("r9D03EcReadBtn");
        auto *writeBtn = panel.findChild<QPushButton *>("r9D03EcWriteBtn");

        bankEdit->setText("02");
        offEdit->setText("0B");
        readBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(valEdit->text(), QStringLiteral("5A"));
        QCOMPARE(ec->stopCalls, 1u);
        QCOMPARE(ec->startCalls, 1u);
        QCOMPARE(ec->readCalls, 256u);

        // Write confirm cancel issues ZERO EC writes or arbitration
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        valEdit->setText("A5");
        writeBtn->click();
        QCOMPARE(panel.lastError(), -ECANCELED);
        QCOMPARE(ec->writeCalls, 0u);
        QCOMPARE(ec->stopCalls, 1u);

        // Write confirm accept writes arbitrated byte
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        writeBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(ec->writeCalls, 1u);
        QCOMPARE(ec->stopCalls, 2u);
        QCOMPARE(ec->startCalls, 2u);
        QCOMPARE(ec->ram[MockEcTransport::key(2u, 0x0Bu)], static_cast<std::uint8_t>(0xA5u));
    }

    void ocmbClientAndGnrToggleReadWrite() {
        auto bus = std::make_shared<MockLowLevelBus>();
        bus->ocmbRespData = 0x00401234u;
        bus->ocmbCompletion = 0x00u;

        R9D03RwDebugPanel panel(makeMockContext(bus));
        auto *variantCombo = panel.findChild<QComboBox *>("r9D03OcmbVariantCombo");
        auto *gnrCheck = panel.findChild<QCheckBox *>("r9D03OcmbGnrCheck");
        auto *cmdCombo = panel.findChild<QComboBox *>("r9D03OcmbCmdPresetCombo");
        auto *domCombo = panel.findChild<QComboBox *>("r9D03OcmbDomainPresetCombo");
        auto *cmdEdit = panel.findChild<QLineEdit *>("r9D03OcmbCmdEdit");
        auto *p1Edit = panel.findChild<QLineEdit *>("r9D03OcmbParam1Edit");
        auto *p2Edit = panel.findChild<QLineEdit *>("r9D03OcmbParam2Edit");
        auto *dataEdit = panel.findChild<QLineEdit *>("r9D03OcmbDataEdit");
        auto *compLabel = panel.findChild<QLabel *>("r9D03OcmbCompletionLabel");
        auto *readBtn = panel.findChild<QPushButton *>("r9D03OcmbReadBtn");
        auto *writeBtn = panel.findChild<QPushButton *>("r9D03OcmbWriteBtn");

        // Client preset counts (31 cmds, 9 domains)
        QVERIFY(!gnrCheck->isChecked());
        QCOMPARE(cmdCombo->count(), 31);
        QCOMPARE(domCombo->count(), 9);

        // Toggle GNR mode -> switches to GNR-SP (33 cmds, 11 domains incl. ID_GT 0x01)
        gnrCheck->setChecked(true);
        QCOMPARE(variantCombo->currentData().toInt(),
                 static_cast<int>(R84OcmbVariant::GnrSp));
        QCOMPARE(cmdCombo->count(), 33);
        QCOMPARE(domCombo->count(), 11);
        QVERIFY(domCombo->itemText(1).contains(QStringLiteral("ID_GT")));

        // GNR-SP read with 13-bit InstanceID 0x201 (> 0xFF!)
        cmdEdit->setText("10");
        p1Edit->setText("02");
        p2Edit->setText("201");
        readBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(dataEdit->text(), QStringLiteral("00401234"));
        QVERIFY(compLabel->text().contains("SUCCESS"));
        const std::uint32_t expectedEdx =
            r84EncodeOcmbEdx(R84OcmbVariant::GnrSp, 0x10u, 0x02u, 0x201u, R84S01Mode::SafeHardwareWrite);
        QCOMPARE(bus->lastOcmbEdxWritten, expectedEdx);

        // NVL variant has 39 commands, 8 domains
        variantCombo->setCurrentIndex(variantCombo->findData(static_cast<int>(R84OcmbVariant::Nvl)));
        QVERIFY(gnrCheck->isChecked());
        QCOMPARE(cmdCombo->count(), 39);
        QCOMPARE(domCombo->count(), 8);

        // Write confirm cancel -> no new MSR 0x150 write
        const std::size_t writesBefore = bus->writes.size();
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        cmdEdit->setText("11");
        p1Edit->setText("00");
        p2Edit->setText("00");
        dataEdit->setText("CAFE0001");
        writeBtn->click();
        QCOMPARE(panel.lastError(), -ECANCELED);
        QCOMPARE(bus->writes.size(), writesBefore);

        // Write confirm accept -> issues MSR 0x150 write with exact data
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        writeBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(bus->lastOcmbEaxWritten, static_cast<std::uint32_t>(0xCAFE0001u));
    }

    void biosMbMsrAndGnrSpPcieReadWrite() {
        auto bus = std::make_shared<MockLowLevelBus>();
        bus->biosMbRespData = 0xABCD1234u;
        bus->biosMbCompletion = 0x00u;

        R9D03RwDebugPanel panel(makeMockContext(bus));
        auto *trCombo = panel.findChild<QComboBox *>("r9D03BiosMbTransportCombo");
        auto *nvlCheck = panel.findChild<QCheckBox *>("r9D03BiosMbNvlCheck");
        auto *p2Combo = panel.findChild<QComboBox *>("r9D03BiosMbParam2PresetCombo");
        auto *cmdEdit = panel.findChild<QLineEdit *>("r9D03BiosMbCmdEdit");
        auto *p1Edit = panel.findChild<QLineEdit *>("r9D03BiosMbParam1Edit");
        auto *p2Edit = panel.findChild<QLineEdit *>("r9D03BiosMbParam2Edit");
        auto *dataEdit = panel.findChild<QLineEdit *>("r9D03BiosMbDataEdit");
        auto *compLabel = panel.findChild<QLabel *>("r9D03BiosMbCompletionLabel");
        auto *readBtn = panel.findChild<QPushButton *>("r9D03BiosMbReadBtn");
        auto *writeBtn = panel.findChild<QPushButton *>("r9D03BiosMbWriteBtn");

        // Preset toggle Client (9) -> NVL (8)
        QCOMPARE(p2Combo->count(), 9);
        nvlCheck->setChecked(true);
        QCOMPARE(p2Combo->count(), 8);

        // MSR 0x607/0x608 read
        trCombo->setCurrentIndex(trCombo->findData(static_cast<int>(R84BiosMbTransport::Msr607_608)));
        cmdEdit->setText("37");
        p1Edit->setText("04");
        p2Edit->setText("00");
        readBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(dataEdit->text(), QStringLiteral("ABCD1234"));
        QVERIFY(compLabel->text().contains("SUCCESS"));
        QCOMPARE(bus->lastBiosIfaceWritten, r84EncodeBiosMbInterface(0x37u, 0x04u, 0x00u));

        // GNR-SP Punit PCIe (0x194/0x190) write confirm cancel then accept
        trCombo->setCurrentIndex(trCombo->findData(static_cast<int>(R84BiosMbTransport::GnrSpPunitPcie)));
        const std::size_t writesBefore = bus->writes.size();
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        dataEdit->setText("0000FACE");
        writeBtn->click();
        QCOMPARE(panel.lastError(), -ECANCELED);
        QCOMPARE(bus->writes.size(), writesBefore);

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        writeBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(bus->lastBiosDataWritten, static_cast<std::uint32_t>(0x0000FACEu));
        QVERIFY(compLabel->text().contains("SUCCESS"));
    }

    void biosMbSprPcuCr1DiscoveryReadWriteAndTimeout() {
        // 1. Auto-discovery via pciSysfs (non-hardcoded bus 0x7F, ZERO ctor or combo-switch I/O!)
        auto bus = std::make_shared<MockLowLevelBus>();
        bus->mockIntelCpu = true;
        bus->biosMbRespData = 0x13579BDFu;
        bus->biosMbCompletion = 0x00u;

        auto sysfs = std::make_shared<MockPciSysfsTransport>();
        sysfs->devices.push_back(MockPciSysfsDevice("0000:7f:1e.1", "0x8086", "0x3259"));

        R9D03RwDebugPanel panel(makeMockContext(bus, std::shared_ptr<MockEcTransport>(), sysfs));
        QCOMPARE(bus->totalCalls, 0u);
        QCOMPARE(sysfs->listCalls, 0u);

        auto *trCombo = panel.findChild<QComboBox *>("r9D03BiosMbTransportCombo");
        auto *cpuSpin = panel.findChild<QSpinBox *>("r9D03BiosMbCpuSpin");
        auto *busEdit = panel.findChild<QLineEdit *>("r9D03BiosMbPunitBusEdit");
        auto *devEdit = panel.findChild<QLineEdit *>("r9D03BiosMbPunitDevEdit");
        auto *fnEdit = panel.findChild<QLineEdit *>("r9D03BiosMbPunitFnEdit");
        auto *cmdEdit = panel.findChild<QLineEdit *>("r9D03BiosMbCmdEdit");
        auto *p1Edit = panel.findChild<QLineEdit *>("r9D03BiosMbParam1Edit");
        auto *p2Edit = panel.findChild<QLineEdit *>("r9D03BiosMbParam2Edit");
        auto *dataEdit = panel.findChild<QLineEdit *>("r9D03BiosMbDataEdit");
        auto *compLabel = panel.findChild<QLabel *>("r9D03BiosMbCompletionLabel");
        auto *outEdit = panel.findChild<QPlainTextEdit *>("r9D03BiosMbOutput");
        auto *readBtn = panel.findChild<QPushButton *>("r9D03BiosMbReadBtn");
        auto *writeBtn = panel.findChild<QPushButton *>("r9D03BiosMbWriteBtn");

        const int sprIdx = trCombo->findData(static_cast<int>(R84BiosMbTransport::SprPcuCr1Pci));
        QVERIFY(sprIdx >= 0);
        QCOMPARE(trCombo->itemText(sprIdx), QStringLiteral("SPR PCU CR1 PCI (0x90 / 0x8C)"));
        trCombo->setCurrentIndex(sprIdx);

        // Zero HW/sysfs I/O on combo selection; B:D:F edits enabled and Bus switched to "auto"
        QCOMPARE(bus->totalCalls, 0u);
        QCOMPARE(sysfs->listCalls, 0u);
        QVERIFY(!cpuSpin->isEnabled());
        QVERIFY(busEdit->isEnabled() && devEdit->isEnabled() && fnEdit->isEnabled());
        QCOMPARE(busEdit->text(), QStringLiteral("auto"));

        cmdEdit->setText("01");
        p1Edit->setText("00");
        p2Edit->setText("00");
        readBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(sysfs->listCalls, 1u);
        QCOMPARE(bus->lastBiosBus, 0x7Fu);
        QCOMPARE(bus->lastBiosDev, 30u);
        QCOMPARE(bus->lastBiosFn, 1u);
        QCOMPARE(busEdit->text(), QStringLiteral("7F"));
        QCOMPARE(devEdit->text(), QStringLiteral("1E"));
        QCOMPARE(fnEdit->text(), QStringLiteral("1"));
        QCOMPARE(dataEdit->text(), QStringLiteral("13579BDF"));
        QVERIFY(compLabel->text().contains("SUCCESS"));
        QVERIFY(outEdit->toPlainText().contains("SPR PCU CR1 PCI 0x90/0x8C"));

        // Explicit B:D:F override via writeBtn->click() (zero extra sysfs discovery calls!)
        busEdit->setText("3F");
        devEdit->setText("1E");
        fnEdit->setText("1");
        dataEdit->setText("00112233");
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        writeBtn->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(sysfs->listCalls, 1u);
        QCOMPARE(bus->lastBiosBus, 0x3Fu);
        QCOMPARE(bus->lastBiosDataWritten, static_cast<std::uint32_t>(0x00112233u));

        // 2. Fallback PCI scan (bus 0xFF when pciSysfs absent) + write confirm gate + timeout
        auto fallbackBus = std::make_shared<MockLowLevelBus>();
        fallbackBus->mockIntelCpu = true;
        fallbackBus->biosMbCompletion = 0x06u; // LOCKED
        fallbackBus->pciRegs[MockLowLevelBus::pciKey(0xFFu, 30u, 1u, 0x00u)] = 0x32598086u;

        R9D03RwDebugPanel fbPanel(makeMockContext(fallbackBus));
        auto *fbCombo = fbPanel.findChild<QComboBox *>("r9D03BiosMbTransportCombo");
        auto *fbBusEdit = fbPanel.findChild<QLineEdit *>("r9D03BiosMbPunitBusEdit");
        auto *fbCmdEdit = fbPanel.findChild<QLineEdit *>("r9D03BiosMbCmdEdit");
        auto *fbDataEdit = fbPanel.findChild<QLineEdit *>("r9D03BiosMbDataEdit");
        auto *fbCompLabel = fbPanel.findChild<QLabel *>("r9D03BiosMbCompletionLabel");
        fbCombo->setCurrentIndex(fbCombo->findData(static_cast<int>(R84BiosMbTransport::SprPcuCr1Pci)));
        fbBusEdit->setText(""); // empty triggers auto-discovery too!
        fbCmdEdit->setText("37");
        fbDataEdit->setText("A5A50001");

        // Confirm cancel -> ZERO cpuid or PCI discovery I/O
        fbPanel.setConfirmHook([](const QString &, const QString &) { return false; });
        QCOMPARE(fbPanel.executeBiosMbWrite(), -ECANCELED);
        QCOMPARE(fallbackBus->totalCalls, 0u);

        // Confirm accept -> auto-discovers 0xFF:1E.1 and writes 0x8C/0x90
        fbPanel.setConfirmHook([](const QString &, const QString &) { return true; });
        QCOMPARE(fbPanel.executeBiosMbWrite(), 0);
        QCOMPARE(fallbackBus->lastBiosBus, 0xFFu);
        QCOMPARE(fallbackBus->lastBiosDataWritten, static_cast<std::uint32_t>(0xA5A50001u));
        QCOMPARE(fbBusEdit->text(), QStringLiteral("FF"));
        QVERIFY(fbCompLabel->text().contains("LOCKED"));

        // Timeout on stuck RUN_BUSY -> -ETIMEDOUT
        fallbackBus->sprBiosMbKeepBusy = true;
        QCOMPARE(fbPanel.executeBiosMbRead(false), -ETIMEDOUT);

        // 3. Absent 8086:3259 -> -ENODEV on both read and write
        auto emptyBus = std::make_shared<MockLowLevelBus>();
        emptyBus->mockIntelCpu = true;
        R9D03RwDebugPanel absentPanel(makeMockContext(emptyBus));
        auto *abCombo = absentPanel.findChild<QComboBox *>("r9D03BiosMbTransportCombo");
        abCombo->setCurrentIndex(abCombo->findData(static_cast<int>(R84BiosMbTransport::SprPcuCr1Pci)));
        QCOMPARE(absentPanel.executeBiosMbRead(false), -ENODEV);
        absentPanel.setConfirmHook([](const QString &, const QString &) { return true; });
        QCOMPARE(absentPanel.executeBiosMbWrite(), -ENODEV);
    }

    void offlineCaptureDecodeAllEightToolsAndErrors() {
        // Strictly detached panel (no live bus or EC!)
        R9PanelLiveContext detachedCtx;
        detachedCtx.suppressDialogs = true;
        R9D03RwDebugPanel panel(detachedCtx);

        const char *const kCaptures[8] = {
            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-msr\","
            "\"inputs\":{\"logical_cpus\":[0,2],\"msr_hex\":\"1A0\","
            "\"core_values_hex\":[\"0000001122334455\",\"000000AABBCCDDEE\"],\"combo_index\":0}}",

            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ioport\","
            "\"inputs\":{\"port_hex\":\"80\",\"width\":\"byte\",\"port_value_hex\":\"5A\"}}",

            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-pci\","
            "\"inputs\":{\"devices\":[{\"bus\":0,\"dev\":0,\"fn\":0,\"vid\":32902,\"did\":12888}]}}",

            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-memory\","
            "\"inputs\":{\"address_hex\":\"FED10000\",\"dword0_hex\":\"DEADBEEF\"}}",

            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ecram\","
            "\"inputs\":{\"bank_hex\":\"02\",\"byte0_hex\":\"7C\"}}",

            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ocmb\","
            "\"inputs\":{\"cmd_hex\":\"10\",\"param1_hex\":\"0\",\"param2_hex\":\"0\","
            "\"completion_code\":0,\"response_data_hex\":\"11223344\"}}",

            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-ocmb-gnr\","
            "\"inputs\":{\"is_nvl\":true,\"cmd_hex\":\"10\",\"param1_hex\":\"0\","
            "\"param2_hex\":\"201\",\"completion_code\":0,\"response_data_hex\":\"55667788\"}}",

            "{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-biosmb\","
            "\"inputs\":{\"is_gnr_sp\":true,\"cmd_hex\":\"37\",\"param1_hex\":\"0\","
            "\"param2_hex\":\"0\",\"completion_code\":0,\"response_data_hex\":\"CAFEBABE\"}}"
        };

        for (int i = 0; i < 8; ++i) {
            QString err;
            const int rc = panel.loadOfflineCaptureJson(QString::fromUtf8(kCaptures[i]), &err);
            QVERIFY2(rc == 0, qPrintable(err));
            QVERIFY(panel.captureResultTable()->rowCount() >= 1);
        }

        // SPR PCU CR1 offline capture (is_spr: true -> PCI 0x8C/0x90)
        {
            QString err;
            const int rc = panel.loadOfflineCaptureJson(
                QStringLiteral("{\"schema\":1,\"board\":\"global\",\"action\":\"r84-s01-rw-biosmb\","
                               "\"inputs\":{\"is_spr\":true,\"cmd_hex\":\"01\",\"param1_hex\":\"0\","
                               "\"param2_hex\":\"0\",\"completion_code\":0,\"response_data_hex\":\"13572468\"}}"),
                &err);
            QVERIFY2(rc == 0, qPrintable(err));
            QVERIFY(panel.captureResultTable()->rowCount() >= 3);
            QCOMPARE(panel.captureResultTable()->item(0, 2)->text(), QStringLiteral("Completion Code 0x0: SUCCESS"));
            QCOMPARE(panel.captureResultTable()->item(1, 2)->text(), QStringLiteral("13572468"));
            QCOMPARE(panel.captureResultTable()->item(2, 2)->text(), QStringLiteral("false"));
        }

        // File-backed load via QTemporaryDir
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString capPath = tmpDir.filePath(QStringLiteral("s01_msr.json"));
        {
            QFile f(capPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(kCaptures[0]);
        }
        QString fileErr;
        QCOMPARE(panel.loadOfflineCaptureFile(capPath, &fileErr), 0);
        QVERIFY(fileErr.isEmpty());

        // Malformed JSON and unknown action cleanly rejected
        QCOMPARE(panel.loadOfflineCaptureJson(QStringLiteral("{bad json")), -EINVAL);
        QCOMPARE(panel.loadOfflineCaptureJson(
            QStringLiteral("{\"schema\":1,\"board\":\"global\",\"action\":\"unknown\",\"inputs\":{}}")),
            -EINVAL);
    }

    void historyExportJsonCsvAndPollTimerLifecycle() {
        auto bus = std::make_shared<MockLowLevelBus>();
        bus->msrRegs[MockLowLevelBus::msrKey(0u, 0x1A0u)] = 0x0000000100000002ULL;

        std::unique_ptr<R9D03RwDebugPanel> panel(new R9D03RwDebugPanel(makeMockContext(bus)));
        panel->tabWidget()->setCurrentIndex(R9D03RwDebugPanel::TabMsr);
        QCOMPARE(panel->executeMsrRead(false), 0);

        // Export JSON & CSV and verify well-formed content
        const QString jsonStr = panel->exportHistoryJson();
        QJsonParseError parseErr;
        const QJsonDocument doc = QJsonDocument::fromJson(jsonStr.toUtf8(), &parseErr);
        QCOMPARE(parseErr.error, QJsonParseError::NoError);
        QVERIFY(doc.isArray());
        QCOMPARE(doc.array().size(), 1);
        QCOMPARE(doc.array().at(0).toObject().value(QStringLiteral("Operation")).toString(),
                 QStringLiteral("msr-read"));

        const QString csvStr = panel->exportHistoryCsv();
        QVERIFY(csvStr.contains("Operation"));
        QVERIFY(csvStr.contains("msr-read"));

        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        QString saveErr;
        QVERIFY(panel->saveHistoryJson(tmpDir.filePath(QStringLiteral("history.json")), &saveErr));
        QVERIFY(panel->saveHistoryCsv(tmpDir.filePath(QStringLiteral("history.csv")), &saveErr));

        // Optional poll timer: user-started, read-only ticks, cleanly stopped on destroy
        const unsigned readsBefore = bus->msrReadCalls;
        panel->setPollIntervalMs(100);
        panel->setPollingEnabled(true);
        QVERIFY(panel->isPollingEnabled());
        QTRY_VERIFY_WITH_TIMEOUT(bus->msrReadCalls >= readsBefore + 2u, 1500);
        QVERIFY(bus->writes.empty()); // Poll ticks are strictly read-only!

        // Destroying while polling is active MUST stop timer safely with no further reads
        panel.reset();
        const unsigned readsAfterDestroy = bus->msrReadCalls;
        QTest::qWait(150);
        QCOMPARE(bus->msrReadCalls, readsAfterDestroy);
    }

    void intelOnlyAmdGuardsAndVendorAgnosticPrimitives() {
        // 1. AuthenticAMD host: OCMB & BIOSMB refuse with -ENODEV and ZERO MSR/PCI/IO/MMIO ops
        auto bus = std::make_shared<MockLowLevelBus>();
        bus->mockAmdCpu = true;
        auto ec = std::make_shared<MockEcTransport>();
        R9D03RwDebugPanel panel(makeMockContext(bus, ec));

        // ZERO ctor I/O (not even cpuid!)
        QCOMPARE(bus->totalCalls, 0u);
        QCOMPARE(bus->hwCalls, 0u);
        QCOMPARE(bus->cpuidCalls, 0u);

        // OCMB read (Client & GNR-SP) -> -ENODEV, 0 HW ops
        auto *ocmbCmdEdit = panel.findChild<QLineEdit *>("r9D03OcmbCmdEdit");
        auto *ocmbP1Edit = panel.findChild<QLineEdit *>("r9D03OcmbParam1Edit");
        auto *ocmbP2Edit = panel.findChild<QLineEdit *>("r9D03OcmbParam2Edit");
        auto *ocmbDataEdit = panel.findChild<QLineEdit *>("r9D03OcmbDataEdit");
        auto *ocmbCompLabel = panel.findChild<QLabel *>("r9D03OcmbCompletionLabel");
        ocmbCmdEdit->setText("10");
        ocmbP1Edit->setText("00");
        ocmbP2Edit->setText("00");
        ocmbDataEdit->setText("12345678");
        QCOMPARE(panel.executeOcmbRead(false), -ENODEV);
        QCOMPARE(panel.lastError(), -ENODEV);
        QVERIFY(ocmbCompLabel->text().contains("ENODEV"));
        QVERIFY(ocmbCompLabel->text().contains("AuthenticAMD"));

        // OCMB write confirm cancel -> -ECANCELED with 0 cpuid & 0 HW ops
        const unsigned cpuidBeforeOcmbCancel = bus->cpuidCalls;
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        QCOMPARE(panel.executeOcmbWrite(), -ECANCELED);
        QCOMPARE(bus->cpuidCalls, cpuidBeforeOcmbCancel);

        // OCMB write confirm accept -> -ENODEV with 0 HW ops
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        QCOMPARE(panel.executeOcmbWrite(), -ENODEV);
        QCOMPARE(panel.lastError(), -ENODEV);

        // BIOSMB read & write (MSR 0x607/608 & GNR-SP PCIe) -> -ENODEV, 0 HW ops
        auto *trCombo = panel.findChild<QComboBox *>("r9D03BiosMbTransportCombo");
        auto *biosCmdEdit = panel.findChild<QLineEdit *>("r9D03BiosMbCmdEdit");
        auto *biosP1Edit = panel.findChild<QLineEdit *>("r9D03BiosMbParam1Edit");
        auto *biosP2Edit = panel.findChild<QLineEdit *>("r9D03BiosMbParam2Edit");
        auto *biosDataEdit = panel.findChild<QLineEdit *>("r9D03BiosMbDataEdit");
        auto *biosCompLabel = panel.findChild<QLabel *>("r9D03BiosMbCompletionLabel");
        biosCmdEdit->setText("37");
        biosP1Edit->setText("00");
        biosP2Edit->setText("00");
        biosDataEdit->setText("CAFEBABE");

        const R84BiosMbTransport kAllTransports[3] = {
            R84BiosMbTransport::Msr607_608,
            R84BiosMbTransport::GnrSpPunitPcie,
            R84BiosMbTransport::SprPcuCr1Pci
        };
        for (int tr = 0; tr < 3; ++tr) {
            const R84BiosMbTransport mode = kAllTransports[tr];
            trCombo->setCurrentIndex(trCombo->findData(static_cast<int>(mode)));
            QCOMPARE(panel.executeBiosMbRead(false), -ENODEV);
            QVERIFY(biosCompLabel->text().contains("ENODEV"));
            QVERIFY(biosCompLabel->text().contains("AuthenticAMD"));

            const unsigned cpuidBeforeBiosCancel = bus->cpuidCalls;
            panel.setConfirmHook([](const QString &, const QString &) { return false; });
            QCOMPARE(panel.executeBiosMbWrite(), -ECANCELED);
            QCOMPARE(bus->cpuidCalls, cpuidBeforeBiosCancel);

            panel.setConfirmHook([](const QString &, const QString &) { return true; });
            QCOMPARE(panel.executeBiosMbWrite(), -ENODEV);
        }

        // Auto-poll on TabOcmb stops automatically on -ENODEV with 0 HW ops!
        panel.tabWidget()->setCurrentIndex(R9D03RwDebugPanel::TabOcmb);
        panel.setPollIntervalMs(25);
        panel.setPollingEnabled(true);
        QTRY_VERIFY_WITH_TIMEOUT(!panel.isPollingEnabled(), 1000);
        QCOMPARE(panel.lastError(), -ENODEV);

        QCOMPARE(bus->hwCalls, 0u);
        QVERIFY(bus->writes.empty());

        // 2. Raw debug primitives remain 100% vendor-agnostic on AuthenticAMD!
        bus->msrRegs[MockLowLevelBus::msrKey(0u, 0xC0010293u)] = 0x11223344ULL;
        panel.findChild<QLineEdit *>("r9D03MsrAddrEdit")->setText("C0010293");
        QCOMPARE(panel.executeMsrRead(false), 0);

        bus->ioRegs[0x80u] = 0x5Au;
        panel.findChild<QLineEdit *>("r9D03IoPortEdit")->setText("80");
        QCOMPARE(panel.executeIoRead(false), 0);

        bus->pciRegs[MockLowLevelBus::pciKey(0u, 0u, 0u, 0u)] = 0x14d81022u;
        panel.findChild<QLineEdit *>("r9D03PciBusEdit")->setText("00");
        panel.findChild<QLineEdit *>("r9D03PciDevEdit")->setText("00");
        panel.findChild<QLineEdit *>("r9D03PciFnEdit")->setText("0");
        panel.findChild<QLineEdit *>("r9D03PciOffsetEdit")->setText("00");
        QCOMPARE(panel.executePciRead(false), 0);

        bus->memRegs[0xFED80000ULL] = 0xDEADBEEFu;
        panel.findChild<QLineEdit *>("r9D03MemAddrEdit")->setText("FED80000");
        QCOMPARE(panel.executeMemRead(false), 0);

        ec->ram[MockEcTransport::key(2u, 0x0Bu)] = 0x33u;
        panel.findChild<QLineEdit *>("r9D03EcBankEdit")->setText("02");
        panel.findChild<QLineEdit *>("r9D03EcOffsetEdit")->setText("0B");
        QCOMPARE(panel.executeEcRamRead(false), 0);

        // 3. GenuineIntel host succeeds normally on OCMB & BIOSMB!
        auto intelBus = std::make_shared<MockLowLevelBus>();
        intelBus->mockIntelCpu = true;
        R9D03RwDebugPanel intelPanel(makeMockContext(intelBus, ec));
        intelPanel.setConfirmHook([](const QString &, const QString &) { return true; });
        intelPanel.findChild<QLineEdit *>("r9D03OcmbCmdEdit")->setText("10");
        intelPanel.findChild<QLineEdit *>("r9D03OcmbParam1Edit")->setText("00");
        intelPanel.findChild<QLineEdit *>("r9D03OcmbParam2Edit")->setText("00");
        intelPanel.findChild<QLineEdit *>("r9D03OcmbDataEdit")->setText("0000CAFE");
        QCOMPARE(intelPanel.executeOcmbRead(false), 0);
        QCOMPARE(intelPanel.executeOcmbWrite(), 0);

        intelPanel.findChild<QLineEdit *>("r9D03BiosMbCmdEdit")->setText("37");
        intelPanel.findChild<QLineEdit *>("r9D03BiosMbParam1Edit")->setText("00");
        intelPanel.findChild<QLineEdit *>("r9D03BiosMbParam2Edit")->setText("00");
        intelPanel.findChild<QLineEdit *>("r9D03BiosMbDataEdit")->setText("0000BEEF");
        QCOMPARE(intelPanel.executeBiosMbRead(false), 0);
        QCOMPARE(intelPanel.executeBiosMbWrite(), 0);
    }
};

QTEST_MAIN(R9D03GuiTest)
#include "r9_d03_gui_test.moc"
