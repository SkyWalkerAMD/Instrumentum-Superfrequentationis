// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d06_amd_oc_widget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QtTest>

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

std::uint32_t floatToBits(float f) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(float));
    return bits;
}

class TestVirtualClock final : public R8Clock {
public:
    std::uint64_t now = 0;
    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        now += us;
        return 0;
    }
};

class MockGuiLowLevelBus final : public R8LowLevelBus {
public:
    TestVirtualClock clk;
    std::map<std::uint64_t, std::uint64_t> mem;
    std::map<std::uint64_t, std::uint64_t> msrs;
    std::map<std::uint32_t, std::uint32_t> pci;
    std::function<CpuIdReply(unsigned, std::uint32_t, std::uint32_t)> cpuidFn;
    std::uint32_t lastSmnAddr = 0;
    std::vector<std::uint32_t> smnAddrLog;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> smnWriteLog;
    std::uint32_t smnDefaultResponse = 0x01u;
    std::uint32_t smnDefaultArg = 0x1234u;
    int readOps = 0;
    int writeOps = 0;
    int cpuidCalls = 0;
    int msrWriteOps = 0;
    int pciWriteOps = 0;
    int memWriteOps = 0;
    std::uint64_t mperfStep = 0;
    std::uint64_t aperfStep = 0;
    int fchSmbWrites = 0;
    int intelSmbIoOps = 0;
    std::map<std::uint16_t, std::uint16_t> fchSmbWords;
    std::uint8_t fchSmbSts = 0;
    std::uint8_t fchSmbCmd = 0;
    std::uint8_t fchSmbAddr = 0;
    std::uint8_t fchSmbDat0 = 0;
    std::uint8_t fchSmbDat1 = 0;
    std::uint8_t intelSmbSts = 0;
    std::uint8_t ecBank = 0;
    std::uint8_t ecPendingAddr = 0;
    std::uint8_t ecPendingRead = 0;
    bool ecObfReady = false;
    int ecState = 0; // 0=Idle, 1=ReadAddr, 2=WriteAddr, 3=WriteData
    std::map<std::uint16_t, std::uint8_t> ecPortRam;

    static std::uint64_t msrKey(unsigned cpu, std::uint32_t reg) {
        return (static_cast<std::uint64_t>(cpu) << 32) | reg;
    }
    static std::uint32_t pciKey(unsigned b, unsigned d, unsigned f, std::uint16_t off) {
        return (b << 24) | (d << 19) | (f << 16) | off;
    }

    int checkpoint() const override { return 0; }
    int ioRead(std::uint16_t port, int, std::uint32_t &out) override {
        ++readOps;
        if (port == 0x66u) {
            out = ecObfReady ? 0x01u : 0x00u;
            return 0;
        }
        if (port == 0x62u) {
            out = ecPendingRead;
            ecObfReady = false;
            return 0;
        }
        if (port >= 0x0b00u && port <= 0x0b0fu) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0b00u);
            if (off == 0x00u) out = fchSmbSts;
            else if (off == 0x05u) out = fchSmbDat0;
            else if (off == 0x06u) out = fchSmbDat1;
            else out = 0u;
            return 0;
        }
        if (port >= 0xefa0u && port <= 0xefafu) {
            ++intelSmbIoOps;
            out = (port == 0xefa0u) ? intelSmbSts : 0u;
            return 0;
        }
        out = 0;
        return 0;
    }
    int ioWrite(std::uint16_t port, int, std::uint32_t val) override {
        ++writeOps;
        const std::uint8_t v = static_cast<std::uint8_t>(val & 0xffu);
        if (port == 0x66u) {
            if (v == 0x80u) ecState = 1;
            else if (v == 0x81u) ecState = 2;
            return 0;
        }
        if (port == 0x62u) {
            if (ecState == 1) {
                const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(ecBank) << 8) | v);
                const std::map<std::uint16_t, std::uint8_t>::const_iterator it = ecPortRam.find(k);
                ecPendingRead = (it != ecPortRam.end()) ? it->second : ((ecBank == 0u && v == 0x01u) ? 0x80u : 0u);
                ecObfReady = true;
                ecState = 0;
            } else if (ecState == 2) {
                ecPendingAddr = v;
                ecState = 3;
            } else if (ecState == 3) {
                if (ecPendingAddr == 0xffu) {
                    ecBank = v;
                } else {
                    const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(ecBank) << 8) | ecPendingAddr);
                    ecPortRam[k] = v;
                    if (ecBank == 0u && ecPendingAddr == 0x00u && v != 0u) {
                        ecPortRam[0x0001u] = 0x80u;
                    }
                }
                ecState = 0;
            }
            return 0;
        }
        if (port >= 0x0b00u && port <= 0x0b0fu) {
            const std::uint8_t off = static_cast<std::uint8_t>(port - 0x0b00u);
            if (off == 0x00u) {
                fchSmbSts = static_cast<std::uint8_t>(fchSmbSts & ~v);
            } else if (off == 0x02u) {
                if ((v & 0x40u) != 0u) {
                    const std::uint8_t addr = static_cast<std::uint8_t>(fchSmbAddr & 0xfeu);
                    const bool isRead = (fchSmbAddr & 0x01u) != 0u;
                    if (!isRead) {
                        const std::uint16_t k = static_cast<std::uint16_t>((static_cast<unsigned>(addr) << 8) | fchSmbCmd);
                        fchSmbWords[k] = static_cast<std::uint16_t>(fchSmbDat0) |
                                         static_cast<std::uint16_t>(static_cast<unsigned>(fchSmbDat1) << 8);
                        ++fchSmbWrites;
                    }
                    fchSmbSts = 0x02u;
                }
            } else if (off == 0x03u) {
                fchSmbCmd = v;
            } else if (off == 0x04u) {
                fchSmbAddr = v;
            } else if (off == 0x05u) {
                fchSmbDat0 = v;
            } else if (off == 0x06u) {
                fchSmbDat1 = v;
            }
            return 0;
        }
        if (port >= 0xefa0u && port <= 0xefafu) {
            ++intelSmbIoOps;
            if (port == 0xefa0u) intelSmbSts = static_cast<std::uint8_t>(intelSmbSts & ~v);
            else if (port == 0xefa2u && (v & 0x40u) != 0u) intelSmbSts = 0x02u;
            return 0;
        }
        return 0;
    }
    int ecRead(std::uint8_t, std::uint8_t &out) override { ++readOps; out = 0; return 0; }
    int ecWrite(std::uint8_t, std::uint8_t) override { ++writeOps; return 0; }
    int memRead(std::uint64_t phys, int, std::uint64_t &out) override {
        ++readOps;
        const std::map<std::uint64_t, std::uint64_t>::const_iterator it = mem.find(phys);
        out = (it != mem.end()) ? it->second : 0u;
        return 0;
    }
    int memWrite(std::uint64_t phys, int, std::uint64_t value) override {
        ++writeOps;
        ++memWriteOps;
        mem[phys] = value;
        return 0;
    }
    int pciRead(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t &out) override {
        ++readOps;
        if (b == 0u && d == 0u && f == 0u && off == 0xfcu) {
            // Return SMU OK status for response registers, or data for arg registers.
            if (lastSmnAddr == 0x03b10978u || lastSmnAddr == 0x03b1097cu ||
                lastSmnAddr == 0x03b10970u || lastSmnAddr == 0x03b10578u ||
                lastSmnAddr == 0x03b10570u || lastSmnAddr == 0x03b1057cu ||
                lastSmnAddr == 0x03b10564u || lastSmnAddr == 0x03b10a80u) {
                out = smnDefaultResponse;
                return 0;
            }
            if (lastSmnAddr == 0x03b10998u || lastSmnAddr == 0x03b109c4u ||
                lastSmnAddr == 0x03b10a40u || lastSmnAddr == 0x03b10a88u) {
                out = smnDefaultArg;
                return 0;
            }
        }
        const std::map<std::uint32_t, std::uint32_t>::const_iterator it = pci.find(pciKey(b, d, f, off));
        out = (it != pci.end()) ? it->second : 0u;
        return 0;
    }
    int pciWrite(unsigned b, unsigned d, unsigned f, std::uint16_t off, int, std::uint32_t value) override {
        ++writeOps;
        ++pciWriteOps;
        if (b == 0u && d == 0u && f == 0u && off == 0xf8u) {
            lastSmnAddr = value;
            smnAddrLog.push_back(value);
        } else if (b == 0u && d == 0u && f == 0u && off == 0xfcu) {
            smnWriteLog.push_back(std::make_pair(lastSmnAddr, value));
        }
        pci[pciKey(b, d, f, off)] = value;
        return 0;
    }
    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        ++readOps;
        const std::uint64_t k = msrKey(cpu, reg);
        const std::map<std::uint64_t, std::uint64_t>::const_iterator it = msrs.find(k);
        out = (it != msrs.end()) ? it->second : 0u;
        if (reg == 0x000000e7u && mperfStep != 0u) {
            msrs[k] = out + mperfStep;
        } else if (reg == 0x000000e8u && aperfStep != 0u) {
            msrs[k] = out + aperfStep;
        }
        return 0;
    }
    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        ++writeOps;
        ++msrWriteOps;
        msrs[msrKey(cpu, reg)] = value;
        return 0;
    }
    CpuIdReply cpuid(unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) override {
        ++cpuidCalls;
        if (cpuidFn) return cpuidFn(cpu, leaf, subleaf);
        return CpuIdReply();
    }
    R8Clock &clock() override { return clk; }
};

class MockGuiEc final : public R8EcTransport {
public:
    std::map<std::uint16_t, std::uint8_t> ram;
    int readOps = 0;
    int writeOps = 0;
    int stopCount = 0;
    int startCount = 0;

    static std::uint16_t key(std::uint8_t b, std::uint8_t o) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(b) << 8) | o);
    }

    int readEcRamByte(std::uint8_t b, std::uint8_t o, std::uint8_t &out) override {
        ++readOps;
        if (b == 0u && o == 0x01u) {
            out = 0x80u;
            return 0;
        }
        const std::map<std::uint16_t, std::uint8_t>::const_iterator it = ram.find(key(b, o));
        out = (it != ram.end()) ? it->second : 0u;
        return 0;
    }
    int writeEcRamByte(std::uint8_t b, std::uint8_t o, std::uint8_t v) override {
        ++writeOps;
        ram[key(b, o)] = v;
        return 0;
    }
    int readEcRamWord(std::uint8_t b, std::uint8_t o, std::uint16_t &out) override {
        std::uint8_t lo = 0, hi = 0;
        int rc = readEcRamByte(b, o, lo);
        if (rc == 0) rc = readEcRamByte(b, static_cast<std::uint8_t>(o + 1u), hi);
        out = static_cast<std::uint16_t>(lo | (static_cast<unsigned>(hi) << 8));
        return rc;
    }
    int writeEcRamWord(std::uint8_t b, std::uint8_t o, std::uint16_t v) override {
        int rc = writeEcRamByte(b, o, static_cast<std::uint8_t>(v & 0xffu));
        if (rc == 0) rc = writeEcRamByte(b, static_cast<std::uint8_t>(o + 1u), static_cast<std::uint8_t>((v >> 8) & 0xffu));
        return rc;
    }
    int stopEc() override { ++stopCount; return writeEcRamByte(4u, 0x00u, 0x00u); }
    int startEc() override { ++startCount; return writeEcRamByte(4u, 0x00u, 0x02u); }
    int readEcI2c(std::uint8_t, std::uint8_t, std::uint8_t *buf, std::size_t len) override {
        if (!buf || len == 0u) return -EINVAL;
        std::memset(buf, 0, len);
        return 0;
    }
    int writeEcI2c(std::uint8_t, std::uint8_t, const std::uint8_t *, std::size_t) override {
        ++writeOps;
        return 0;
    }
};

class MockGuiSmbus final : public R8SmbusI2cTransport {
public:
    std::map<std::uint16_t, std::uint8_t> regs;
    int readOps = 0;
    int writeOps = 0;
    std::uint8_t lastAddr = 0;
    std::uint8_t lastReg = 0;
    std::uint8_t lastVal = 0;

    static std::uint16_t key(std::uint8_t a, std::uint8_t r) {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(a) << 8) | r);
    }

    R8BusProbeStatus probeAddress(std::uint8_t, R8BusStatus *diag) override {
        if (diag) *diag = R8BusStatus{};
        return R8BusProbeStatus::Hit;
    }
    int readByte(std::uint8_t a, std::uint8_t r, std::uint8_t &out, R8BusStatus *) override {
        ++readOps;
        const std::map<std::uint16_t, std::uint8_t>::const_iterator it = regs.find(key(a, r));
        out = (it != regs.end()) ? it->second : 0u;
        return 0;
    }
    int writeByte(std::uint8_t a, std::uint8_t r, std::uint8_t v, R8BusStatus *) override {
        ++writeOps;
        lastAddr = a;
        lastReg = r;
        lastVal = v;
        regs[key(a, r)] = v;
        return 0;
    }
    int readWord(std::uint8_t, std::uint8_t, std::uint16_t &out, R8BusStatus *) override {
        ++readOps;
        out = 0;
        return 0;
    }
    int writeWord(std::uint8_t, std::uint8_t, std::uint16_t, R8BusStatus *) override {
        ++writeOps;
        return 0;
    }
    int readBlock(std::uint8_t, const std::uint8_t *, std::size_t, std::uint8_t *, std::size_t, R8BusStatus *) override {
        return -ENOTSUP;
    }
    int writeBlock(std::uint8_t, const std::uint8_t *, std::size_t, const std::uint8_t *, std::size_t, R8BusStatus *) override {
        return -ENOTSUP;
    }
    int resetController() override { return 0; }
};

class MockGuiSmu final : public R8AmdSmuTransport {
public:
    std::uint8_t nextStatus = 0x01u;
    std::uint32_t nextData = 0x55aau;
    int totalWrites = 0;
    int flushCount = 0;
    bool ocEnabled = false;
    int lastAllCoreMhz = 0;
    int lastOcVidMv = 0;
    std::uint32_t lastFmax = 0;
    std::vector<std::pair<std::uint8_t, std::uint64_t>> biosLog;
    std::vector<std::pair<std::uint8_t, std::uint32_t>> mp1Log;
    std::vector<std::pair<int, int>> perCcxLog;

    R8AmdSmuReply biosSmuCmd(std::uint8_t cmd, std::uint64_t arg) override {
        ++totalWrites;
        biosLog.push_back(std::make_pair(cmd, arg));
        R8AmdSmuReply r;
        r.smuStatus = nextStatus;
        r.data = nextData;
        return r;
    }
    R8AmdSmuReply mp1SmuCmd(std::uint8_t cmd, std::uint32_t arg) override {
        ++totalWrites;
        mp1Log.push_back(std::make_pair(cmd, arg));
        R8AmdSmuReply r;
        r.smuStatus = nextStatus;
        r.data = nextData;
        return r;
    }
    R8AmdSmuReply testSmcCmd(std::uint32_t, std::uint32_t, bool) override {
        ++totalWrites;
        R8AmdSmuReply r;
        r.smuStatus = nextStatus;
        r.data = nextData;
        return r;
    }
    int setOcMode(bool enable) override {
        ++totalWrites;
        ocEnabled = enable;
        return 0;
    }
    int setOcVidMv(int mv) override {
        ++totalWrites;
        lastOcVidMv = mv;
        return 0;
    }
    int setAllCoreFreqMhz(int mhz) override {
        ++totalWrites;
        lastAllCoreMhz = mhz;
        return 0;
    }
    int setPerCcxFreqMhz(int ccx, int mhz) override {
        ++totalWrites;
        perCcxLog.push_back(std::make_pair(ccx, mhz));
        return 0;
    }
    int setPerCoreFreqMhz(int, int, int, int) override {
        ++totalWrites;
        return 0;
    }
    int setPboFmaxOffset(std::uint32_t offsetMhz) override {
        ++totalWrites;
        lastFmax = offsetMhz;
        return 0;
    }
    int setCurveOptAllCore(int) override {
        ++totalWrites;
        return 0;
    }
    int setCurveOptPerCore(int, int, int) override {
        ++totalWrites;
        return 0;
    }
    int toggleDynamicMem(bool) override {
        ++totalWrites;
        return 0;
    }
    int flushCacheX3d() override {
        ++flushCount;
        return 0;
    }
};

struct TestHarness {
    std::shared_ptr<MockGuiLowLevelBus> bus;
    std::shared_ptr<MockGuiEc> ec;
    std::shared_ptr<MockGuiSmbus> smb0;
    std::shared_ptr<MockGuiSmbus> smb1;
    std::shared_ptr<MockGuiSmu> smu;
    R9PanelLiveContext ctx;

    TestHarness() {
        bus.reset(new MockGuiLowLevelBus());
        ec.reset(new MockGuiEc());
        smb0.reset(new MockGuiSmbus());
        smb1.reset(new MockGuiSmbus());
        smu.reset(new MockGuiSmu());

        ctx.transports.clock = std::shared_ptr<R8Clock>(bus, &bus->clk);
        ctx.transports.lowLevel = bus;
        ctx.transports.ec = ec;
        ctx.transports.mbSmb = smb0;
        ctx.transports.ecSmbus = smb1;
        ctx.initialCpu = 0;
        ctx.suppressDialogs = true;
    }
};

} // namespace

class R9D06GuiTest : public QObject {
    Q_OBJECT
private slots:
    void catalogParityAndZeroStartupIo() {
        const R9ParityEntry *entry = findR9ParityByFeatureId("r9.d06.amd_oc");
        QVERIFY(entry != nullptr);
        QCOMPARE(QString::fromStdString(entry->guiObjectName), QStringLiteral("r9D06AmdOcPanel"));
        QCOMPARE(QString::fromStdString(entry->cliCommand), QStringLiteral("r9-amd-oc"));
        QCOMPARE(static_cast<int>(entry->cliSubcommands.size()), 11);

        TestHarness h;
        R9D06AmdOcPanel panel(h.ctx);
        panel.setSmuTransport(h.smu);

        QCOMPARE(panel.objectName(), QStringLiteral("r9D06AmdOcPanel"));
        QCOMPARE(panel.tabs()->count(), 11);

        // ZERO hardware I/O in constructor!
        QCOMPARE(h.bus->readOps, 0);
        QCOMPARE(h.bus->writeOps, 0);
        QCOMPARE(h.ec->readOps, 0);
        QCOMPARE(h.ec->writeOps, 0);
        QCOMPARE(h.smb0->readOps, 0);
        QCOMPARE(h.smb0->writeOps, 0);
        QCOMPARE(h.smu->totalWrites, 0);

        // Granite honesty invariant visible immediately at startup!
        auto *sameBootLbl = panel.findChild<QLabel *>(QStringLiteral("r9D06GraniteSameBootLbl"));
        auto *mp5Lbl = panel.findChild<QLabel *>(QStringLiteral("r9D06GraniteMp5CommitLbl"));
        auto *banner = panel.findChild<QLabel *>(QStringLiteral("r9D06GraniteHonestyBanner"));
        QVERIFY(sameBootLbl != nullptr && mp5Lbl != nullptr && banner != nullptr);
        QCOMPARE(sameBootLbl->text(), QStringLiteral("same_boot_verified=false"));
        QCOMPARE(mp5Lbl->text(), QStringLiteral("mp5_commit_verified=false"));
        QVERIFY(banner->text().contains(QStringLiteral("same_boot_verified=false")));
        QVERIFY(banner->text().contains(QStringLiteral("mp5_commit_verified=false")));
    }

    void detectAndLaunchAudit() {
        TestHarness h;
        h.bus->pci[MockGuiLowLevelBus::pciKey(0u, 0u, 0u, 0x00u)] = 0x15071022u; // Strix Halo

        R9D06AmdOcPanel panel(h.ctx);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06DetectProbeBtn"))->click();

        QVERIFY(panel.platformContext().isAmd);
        QVERIFY(panel.platformContext().isStrixHalo);
        QVERIFY(panel.platformContext().isGpt);
        auto *table = panel.findChild<QTableWidget *>(QStringLiteral("r9D06DetectTable"));
        QVERIFY(table != nullptr);
        QCOMPARE(table->rowCount(), 14);
        QCOMPARE(table->item(8, 0)->text(), QStringLiteral("raphael_sku_match"));
        QCOMPARE(table->item(9, 0)->text(), QStringLiteral("granite_sku_match"));
        QCOMPARE(table->item(10, 0)->text(), QStringLiteral("L3 per CCD"));
        QCOMPARE(table->item(11, 0)->text(), QStringLiteral("Total L3 (MiB)"));
        QCOMPARE(table->item(12, 0)->text(), QStringLiteral("is_x3d"));
        QCOMPARE(table->item(13, 0)->text(), QStringLiteral("is_dual_x3d"));
    }

    void strixHaloPmLiveAndExport() {
        TestHarness h;
        const std::uint64_t base = UINT64_C(0x100000);
        auto fill = [&](std::uint64_t off, std::size_t count, float start) {
            for (std::size_t i = 0; i < count; ++i) {
                h.bus->mem[base + off + i * 4u] = floatToBits(start + static_cast<float>(i));
            }
        };
        fill(0x000u, 69u, 10.0f);
        fill(0x114u, 10u, 1.10f);
        fill(0x13cu, 5u, 0.90f);
        fill(0x154u, 47u, 5.0f);
        fill(0x2a0u, 24u, 1.25f);
        fill(0x300u, 31u, 2000.0f);
        fill(0x4e0u, 14u, 5000.0f);
        fill(0x544u, 14u, 4950.0f);
        fill(0x694u, 8u, 1500.0f);
        fill(0x6d4u, 8u, 1200.0f);
        fill(0x8f4u, 5u, 80.0f);
        fill(0xb6cu, 9u, 5100.0f);
        fill(0xbb0u, 17u * 16u, 42.0f);

        R9D06AmdOcPanel panel(h.ctx);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06StrixReadBtn"))->click();

        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<int>(panel.lastAm3View().railLabels.size()), 6);
        QCOMPARE(static_cast<int>(panel.lastAm3View().throttleResidencies.size()), 32);
        QCOMPARE(static_cast<int>(panel.lastStrixPmSnapshot().perCore.size()), 17);
        QVERIFY(!panel.lastStrixPmSnapshot().same_boot_verified);
        QVERIFY(!panel.lastStrixPmSnapshot().physical_unit_verified);

        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString jsonPath = tmp.filePath(QStringLiteral("strix.json"));
        QVERIFY(panel.exportStrixPmJson(jsonPath));
        QFile f(jsonPath);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QString txt = QString::fromUtf8(f.readAll());
        QVERIFY(txt.contains(QStringLiteral("\"same_boot_verified\": false")));
        QVERIFY(txt.contains(QStringLiteral("\"physical_unit_verified\": false")));
    }

    void cpuFunctionsWriteGateAndExecution() {
        TestHarness h;
        R9D06AmdOcPanel panel(h.ctx);
        panel.setSmuTransport(h.smu);

        // Verify R8 SMN filtered combo excludes GfxVidMargin and includes Strix Halo TDC VDD 0x38
        auto *smnPreset = panel.findChild<QComboBox *>(QStringLiteral("r9D06CfSmnPresetCombo"));
        QVERIFY(smnPreset != nullptr);
        bool sawGfx = false;
        bool sawStrix = false;
        for (int i = 0; i < smnPreset->count(); ++i) {
            if (smnPreset->itemText(i).contains(QStringLiteral("GfxVidMargin"))) sawGfx = true;
            if (smnPreset->itemText(i).contains(QStringLiteral("Strix Halo TDC VDD 0x38"))) sawStrix = true;
        }
        QVERIFY(!sawGfx);
        QVERIFY(sawStrix);

        // 1. Confirmation DENY -> ZERO hardware writes!
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplyTdcBtn"))->click();
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplyCoBtn"))->click();
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplyFmaxBtn"))->click();
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfPerfBiasApplyBtn"))->click();
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfPStateApplyBtn"))->click();
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfAsusDramApplyBtn"))->click();
        QCOMPARE(h.smu->totalWrites, 0);
        QCOMPARE(h.bus->writeOps, 0);
        QCOMPARE(h.smb0->writeOps, 0);

        // 2. Confirmation ALLOW -> executes real core paths!
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06DetectIsStrixCheck"))->setChecked(true);
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06DetectIsGptCheck"))->setChecked(true);

        // D06-BUG-4 + Delta-46 #18: Strix Halo TDC scales *1000 and sends 0x38 + 0x39 + 0x3a
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplyTdcBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<int>(h.smu->mp1Log.size()), 3);
        QCOMPARE(h.smu->mp1Log[0].first, static_cast<std::uint8_t>(0x38u));
        QCOMPARE(h.smu->mp1Log[0].second, static_cast<std::uint32_t>(120000u));
        QCOMPARE(h.smu->mp1Log[1].first, static_cast<std::uint8_t>(0x39u));
        QCOMPARE(h.smu->mp1Log[1].second, static_cast<std::uint32_t>(120000u));
        QCOMPARE(h.smu->mp1Log[2].first, static_cast<std::uint8_t>(0x3au));
        QCOMPARE(h.smu->mp1Log[2].second, static_cast<std::uint32_t>(120000u));

        // Strix Halo THM: sends 0x37 (unscaled) and skips 0x38; non-Strix GPT THM sends 0x37 + 0x38
        h.smu->mp1Log.clear();
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06CfThmPathCheck"))->setChecked(true);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfTdcValueSpin"))->setValue(95);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplyTdcBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<int>(h.smu->mp1Log.size()), 1);
        QCOMPARE(h.smu->mp1Log[0].first, static_cast<std::uint8_t>(0x37u));
        QCOMPARE(h.smu->mp1Log[0].second, static_cast<std::uint32_t>(95u));

        h.smu->mp1Log.clear();
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06DetectIsStrixCheck"))->setChecked(false);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplyTdcBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<int>(h.smu->mp1Log.size()), 2);
        QCOMPARE(h.smu->mp1Log[0].first, static_cast<std::uint8_t>(0x37u));
        QCOMPARE(h.smu->mp1Log[1].first, static_cast<std::uint8_t>(0x38u));
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06DetectIsStrixCheck"))->setChecked(true);
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06CfThmPathCheck"))->setChecked(false);

        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplyCoBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(!h.smu->biosLog.empty());
        QCOMPARE(h.smu->biosLog.back().first, static_cast<std::uint8_t>(0x4cu));

        // Delta-46 #16 & #21: CCX Profile & Skew Ratios drop Wr_ocvid to 1250 mV (0x4e2)
        h.smu->lastOcVidMv = 0;
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplyCcxProfileBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(h.smu->lastOcVidMv, 1250);
        h.smu->lastOcVidMv = 0;
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplySkewBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(h.smu->lastOcVidMv, 1250);

        // D06-BUG-3: Backend 0 FCH MISC 0x10 LUT round-trip (102.5 MHz)
        panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D06CfBclkTargetSpin"))->setValue(102.5);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfBclkApplyBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfBclkReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(std::fabs(panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D06CfBclkCurrentSpin"))->value() - 102.5) < 0.01);

        // D06-BUG-5: Zen 5 12-bit FID (0x410) via GUI P-State apply (isGpt=true)
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06DetectLogicalCpusSpin"))->setValue(1);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfPStateFidSpin"))->setValue(0x410);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfPStateApplyBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<std::uint32_t>(h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010064u)] & 0xfffu),
                 static_cast<std::uint32_t>(0x410u));

        // Perf Bias: R8 AIDA preset (index 1) -> writes 2 MSRs per logical CPU
        h.bus->msrWriteOps = 0;
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06DetectLogicalCpusSpin"))->setValue(2);
        panel.findChild<QComboBox *>(QStringLiteral("r9D06CfPerfBiasCombo"))->setCurrentIndex(1);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfPerfBiasApplyBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(h.bus->msrWriteOps, 4); // 2 MSRs x 2 CPUs

        // Legacy ASUS DRAM 1350 mV -> Crosshair VIII 0x22:03 = 0x0f
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfAsusDramMvSpin"))->setValue(1350);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfAsusDramApplyBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(h.smb0->lastAddr, static_cast<std::uint8_t>(0x22u));
        QCOMPARE(h.smb0->lastReg, static_cast<std::uint8_t>(0x03u));
        QCOMPARE(h.smb0->lastVal, static_cast<std::uint8_t>(0x0fu));
    }

    void percoreCppcLiveOfflineAndGate() {
        TestHarness h;
        // fid=0x90 (144), dfs=9 -> Safe mode: (144*200)/9 = 3200 MHz
        h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010064u)] = UINT64_C(0x00000990);
        // maxPerf=200 (0xc8), nomPerf=166 (0xa6), desPerf=166 (0xa6), epp=0
        h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc00102b3u)] = UINT64_C(0x00a6a6c8);

        R9D06AmdOcPanel panel(h.ctx);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CppcReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.lastCppcState().p0FreqMhz, static_cast<std::uint32_t>(3200u));
        QVERIFY(!panel.lastCppcState().dfsEq9BugWitnessed);

        // Write denied -> 0 MSR writes
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcTargetMhzSpin"))->setValue(3500);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CppcWriteBtn"))->click();
        QCOMPARE(h.bus->msrWriteOps, 0);

        // Write confirmed -> writes 0xC00102B3
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CppcWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(h.bus->msrWriteOps, 1);

        // R14: GUI form sets all 4 has* flags so 0 can be written back cleanly to epp, desPerf, nomPerf
        h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc00102b3u)] = UINT64_C(0x0564abab);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CppcReadBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcMaxPerfSpin"))->value(), 171);
        QCOMPARE(panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcNomPerfSpin"))->value(), 171);
        QCOMPARE(panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcDesPerfSpin"))->value(), 100);
        QCOMPARE(panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcEppSpin"))->value(), 5);

        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcTargetMhzSpin"))->setValue(0);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcDesPerfSpin"))->setValue(0);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcEppSpin"))->setValue(0);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CppcWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc00102b3u)], UINT64_C(0x0000abab));

        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcNomPerfSpin"))->setValue(0);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CppcWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc00102b3u)], UINT64_C(0x000000ab));
    }

    void clkStretchAndGovernors() {
        TestHarness h;
        R9D06AmdOcPanel panel(h.ctx);
        panel.setSmuTransport(h.smu);

        // ClkStretch: repeated start in Safe mode leaks 0 timers, 20 samples complete
        panel.startClkStretch();
        panel.startClkStretch();
        QCOMPARE(panel.clkStretchDetector().leakedTimerCount(), 0u);
        QStringList batch;
        for (int i = 0; i < 20; ++i) {
            batch.push_back(QStringLiteral("98.5,5.400,5.150"));
        }
        panel.findChild<QPlainTextEdit *>(QStringLiteral("r9D06StretchBatchEdit"))->setPlainText(batch.join(QLatin1Char('\n')));
        QVERIFY(panel.ingestClkStretchBatch());
        QCOMPARE(panel.clkStretchDetector().sampleCount(), static_cast<std::size_t>(20u));
        QVERIFY(std::fabs(panel.clkStretchDetector().averageStretchMhz() - 250.0) < 0.5);

        // Slip: cancel blocks writes, confirm enables OC
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        QVERIFY(!panel.stepSlipGovernorLive());
        QCOMPARE(h.smu->totalWrites, 0);

        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        QVERIFY(panel.stepSlipGovernorLive());
        QVERIFY(panel.slipOcActive());
        QVERIFY(h.smu->ocEnabled);

        // By-Core: validate + confirmed apply
        QVERIFY(panel.validateByCoreRules());
        QVERIFY(panel.evaluateByCoreLive());
        auto *logEdit = panel.findChild<QPlainTextEdit *>(QStringLiteral("r9D06ByCoreLogEdit"));
        QVERIFY(logEdit->toPlainText().contains(QStringLiteral("Loaded Cores: 4")));
    }

    void xfrSimAndAmdVfCurvePlot() {
        TestHarness h;
        // fid=0xb0 (176), did=8 -> 4400 MHz; vid=0xc8 (200) -> 200*5+245 = 1245 mV
        const std::uint64_t msrVal = (UINT64_C(200) << 14) | (UINT64_C(8) << 8) | UINT64_C(176);
        h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010293u)] = msrVal;

        R9D06AmdOcPanel panel(h.ctx);
        panel.setSmuTransport(h.smu);
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // XFR models + 92 C thermal guard trip + safe close
        panel.evaluateXfrModelsOffline();
        auto *xfrTbl = panel.findChild<QTableWidget *>(QStringLiteral("r9D06XfrModelTable"));
        QCOMPARE(xfrTbl->rowCount(), 4);
        QCOMPARE(xfrTbl->item(0, 2)->text(), QStringLiteral("empirical_model_unverified=true"));

        panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D06XfrTempSpin"))->setValue(75.0);
        QVERIFY(panel.stepXfrTempGuardLive());
        QVERIFY(panel.xfrSimState().ocEnabled);

        panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D06XfrTempSpin"))->setValue(95.0);
        QVERIFY(panel.stepXfrTempGuardLive());
        QVERIFY(panel.xfrSimState().thermalTripped);
        QVERIFY(!panel.xfrSimState().ocEnabled);
        QCOMPARE(h.smu->lastAllCoreMhz, 3600);
        QCOMPARE(h.smu->lastOcVidMv, 1280);

        QVERIFY(panel.closeXfrSimAction());
        QVERIFY(!panel.xfrSimState().xfrLoop2Connected);

        // AMD V/F: live MSR sample + offline point + QPainter render + worker shutdown + CSV export
        QVERIFY(panel.sampleAmdVfMsrLive());
        panel.findChild<QLineEdit *>(QStringLiteral("r9D06AmdVfRawMsrEdit"))->setText(QStringLiteral("0x003708d0"));
        QVERIFY(panel.decodeAndPlotAmdVfMsrOffline());
        QCOMPARE(panel.vfCurveWidget()->seriesCount(), 1);

        panel.show();
        QVERIFY(QTest::qWaitForWindowExposed(&panel, 1000) ||
                QGuiApplication::platformName() == QLatin1String("offscreen"));
        const QPixmap shot = panel.vfCurveWidget()->grab();
        QVERIFY(!shot.isNull());
        QVERIFY(panel.vfCurveWidget()->paintCount() >= 1u);

        panel.shutdownAmdVfPoolAction();
        QCOMPARE(panel.amdVfWorkerPool().leakedWorkerCount, 0u);
        QCOMPARE(panel.amdVfWorkerPool().deletedWorkerCount, 4u);

        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString csvPath = tmp.filePath(QStringLiteral("amdvf.csv"));
        const AmdVfCsvExportResult exp = panel.exportAmdVfCsv(csvPath);
        QCOMPARE(exp.error, 0);
        QVERIFY(QFile::exists(csvPath));

        // Regression (#309): failed save MUST propagate -EIO in returned AmdVfCsvExportResult
        const AmdVfCsvExportResult expFail = panel.exportAmdVfCsv(QString());
        QCOMPARE(expFail.error, -EIO);
        QCOMPARE(panel.lastError(), -EIO);
    }

    void graniteAuditCriticalHonestyInvariant() {
        TestHarness h;
        R9D06AmdOcPanel panel(h.ctx);

        // Load synthetic 0x620105 (1828 B) zero table
        panel.loadSyntheticGraniteZeroTable();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(panel.lastGraniteAudit().commonWordCount, 301u);
        QCOMPARE(panel.lastGraniteAudit().unitAnchoredCommonCount, 41u);
        QCOMPARE(panel.lastGraniteAudit().tracedUncalibratedCommonCount, 19u);
        QCOMPARE(panel.lastGraniteAudit().unlabelledCommonCount, 241u);
        QCOMPARE(panel.lastGraniteAudit().arrayRowCount, 30u);
        QCOMPARE(panel.lastGraniteAudit().unitAnchoredArrayRowCount, 22u);
        QCOMPARE(panel.lastGraniteAudit().tracedUncalibratedArrayRowCount, 8u);

        // CRITICAL HONESTY INVARIANT assertions (struct + UI + audit JSON + state JSON)
        QVERIFY(!panel.lastGraniteAudit().sameBootVerified);
        QVERIFY(!panel.lastGraniteAudit().mp5CommitVerified);
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("r9D06GraniteSameBootLbl"))->text(),
                 QStringLiteral("same_boot_verified=false"));
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("r9D06GraniteMp5CommitLbl"))->text(),
                 QStringLiteral("mp5_commit_verified=false"));
        QVERIFY(panel.lastGraniteAuditJson().contains(QStringLiteral("\"same_boot_verified\":false")));
        QVERIFY(panel.lastGraniteAuditJson().contains(QStringLiteral("\"mp5_commit_verified\":false")));
        QVERIFY(!panel.lastGraniteAuditJson().contains(QStringLiteral("\"same_boot_verified\":true")));
        QVERIFY(!panel.lastGraniteAuditJson().contains(QStringLiteral("\"mp5_commit_verified\":true")));

        const QString stateJson = panel.exportStateJson();
        QVERIFY(stateJson.contains(QStringLiteral("\"same_boot_verified\": false")));
        QVERIFY(stateJson.contains(QStringLiteral("\"mp5_commit_verified\": false")));

        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QString auditPath = tmp.filePath(QStringLiteral("granite-audit.json"));
        QVERIFY(panel.exportGraniteAuditJson(auditPath));
        QFile af(auditPath);
        QVERIFY(af.open(QIODevice::ReadOnly));
        const QString auditText = QString::fromUtf8(af.readAll());
        QVERIFY(auditText.contains(QStringLiteral("\"same_boot_verified\":false")));
        QVERIFY(auditText.contains(QStringLiteral("\"mp5_commit_verified\":false")));

        // Regression (#309): reject ALL 5 forbidden Granite provenance flags at BOTH root and nested inputs
        static const char *const kForbiddenFlags[5] = {
            "same_boot_verified",
            "mp5_commit_verified",
            "physical_core_binding_verified",
            "physical_unit_verified",
            "runtime_write_enabled"
        };
        for (std::size_t i = 0; i < 5u; ++i) {
            const QString flag = QString::fromLatin1(kForbiddenFlags[i]);
            const QString flatBogus = QStringLiteral(
                "{\"version\":\"0x00620105\",\"%1\":true,\"raw_hex\":\"00\"}").arg(flag);
            QVERIFY(!panel.loadOfflineCaptureJson(flatBogus));
            QCOMPARE(panel.lastError(), -EINVAL);

            const QString nestedBogus = QStringLiteral(
                "{\"board\":\"x870e\",\"action\":\"r8-granite-pm-raw-audit\","
                "\"inputs\":{\"version\":\"0x00620105\",\"%1\":true,\"raw_hex\":\"00\"}}").arg(flag);
            QVERIFY(!panel.loadOfflineCaptureJson(nestedBogus));
            QCOMPARE(panel.lastError(), -EINVAL);
        }
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("r9D06GraniteSameBootLbl"))->text(),
                 QStringLiteral("same_boot_verified=false"));
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("r9D06GraniteMp5CommitLbl"))->text(),
                 QStringLiteral("mp5_commit_verified=false"));
    }

    void tr5FallbackRwEcramAndLiveSmnSmu() {
        TestHarness h;
        R9D06AmdOcPanel panel(h.ctx);
        // NOTE: Do NOT inject mock SMU here -> exercises live BusBacked SMN transport!
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // Live SMN SMU call via PCI 0:0:0 0xF8/0xFC
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplyFmaxBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(h.bus->pciWriteOps > 0);

        // Regression (#309): LiveBusAmdSmuTransport::testSmcCmd uses canonical RSMU addresses
        // 0x03b10924 (flag=true) and 0x03b10530 (flag=false), aligned with cli/r9_d06_cmd.cpp
        panel.findChild<QComboBox *>(QStringLiteral("r9D06CfSmnSubpanelCombo"))->setCurrentIndex(2);
        panel.findChild<QLineEdit *>(QStringLiteral("r9D06CfSmnCustomCmdEdit"))->setText(QStringLiteral("0x12"));
        panel.findChild<QLineEdit *>(QStringLiteral("r9D06CfSmnArgEdit"))->setText(QStringLiteral("0x34"));

        h.bus->smnAddrLog.clear();
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06CfSmnFlagCheck"))->setChecked(true);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfSmnSendBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        bool saw0924 = false;
        for (std::size_t i = 0; i < h.bus->smnAddrLog.size(); ++i) {
            if (h.bus->smnAddrLog[i] == 0x03b10924u) saw0924 = true;
        }
        QVERIFY(saw0924);

        h.bus->smnAddrLog.clear();
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06CfSmnFlagCheck"))->setChecked(false);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfSmnSendBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        bool saw0530 = false;
        for (std::size_t i = 0; i < h.bus->smnAddrLog.size(); ++i) {
            if (h.bus->smnAddrLog[i] == 0x03b10530u) saw0530 = true;
        }
        QVERIFY(saw0530);

        // TR5 Fallback: deny gate -> zero EC/SMBus writes
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5_lineEdit"))->setText(QStringLiteral("1200"));
        panel.findChild<QPushButton *>(QStringLiteral("r9D06Tr5ApplyFirstBtn"))->click();
        QCOMPARE(h.ec->writeOps, 0);

        // TR5 Fallback: confirmed First Apply + Second Apply + Internal BCLK + rw_ecram + mbec-1405
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QPushButton *>(QStringLiteral("r9D06Tr5ApplyFirstBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(h.ec->writeOps > 0);
        QCOMPARE(h.ec->stopCount, h.ec->startCount);

        panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5_lineEdit_15"))->setText(QStringLiteral("4"));
        panel.findChild<QPushButton *>(QStringLiteral("r9D06Tr5ApplySecondBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(!panel.lastTr5SecondResult().legacyLineEdit15BugTriggered);
        QCOMPARE(h.ec->stopCount, h.ec->startCount);

        panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5BclkClk1Edit"))->setText(QStringLiteral("102.5"));
        panel.findChild<QPushButton *>(QStringLiteral("r9D06Tr5ApplyBclkBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(panel.lastTr5BclkResult().fchProgrammed);

        panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5EcramOffEdit"))->setText(QStringLiteral("0x10"));
        panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5EcramValEdit"))->setText(QStringLiteral("0x5a"));
        panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5EcramBankEdit"))->setText(QStringLiteral("0x02"));
        panel.findChild<QPushButton *>(QStringLiteral("r9D06Tr5EcramWriteBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QVERIFY(panel.lastRwEcramResult().ecWriteIssued);

        panel.findChild<QPushButton *>(QStringLiteral("r9D06Tr5ShowMbecBtn"))->click();
        auto *tr5Tbl = panel.findChild<QTableWidget *>(QStringLiteral("r9D06Tr5ResultTable"));
        QCOMPARE(tr5Tbl->rowCount(), 4);

        // D06-R10-11: TR5 BCLK write called lock_tsc() (MSR 0xC0010015 bit 21)
        QVERIFY((h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010015u)] & (UINT64_C(1) << 21)) != 0u);
    }

    void wave2ControlsAndLiveSmuSafety() {
        TestHarness h;
        R9D06AmdOcPanel panel(h.ctx);
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // D06-R10-05: slipVoltSpin_ capped at 1560 mV
        auto *slipVolt = panel.findChild<QSpinBox *>(QStringLiteral("r9D06SlipVoltSpin"));
        QVERIFY(slipVolt != nullptr);
        QCOMPARE(slipVolt->maximum(), 1560);

        // D06-R10-12 + R10-D0708-20: Wave 2 controls (Limits 6-field, OC Enable3, IMax Warn, PState mV/MHz)
        panel.setSmuTransport(h.smu);
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06DetectIsShimadaCheck"))->setChecked(true);
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06CfLimPptCheck"))->setChecked(true);
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06CfLimFmaxCheck"))->setChecked(true);
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06CfLimScalarCheck"))->setChecked(true);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfLimFmaxSpin"))->setValue(150);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfLimScalarSpin"))->setValue(5);
        h.smu->mp1Log.clear();
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfApplyLimitsBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(static_cast<int>(h.smu->mp1Log.size()), 3); // PPT 0x56, Fmax 0x70, Scalar 0x5b
        QCOMPARE(h.smu->mp1Log[1].first, static_cast<std::uint8_t>(0x70u));
        QCOMPARE(h.smu->mp1Log[2].first, static_cast<std::uint8_t>(0x5bu));

        h.smu->biosLog.clear();
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfOcEnable3Btn"))->click();
        QCOMPARE(panel.lastError(), 0);
        QCOMPARE(h.smu->biosLog.back().first, static_cast<std::uint8_t>(0x25u));

        // Read-only IMax warn button executes without confirmation prompt
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfReadImaxWarnBtn"))->click();
        QVERIFY(panel.findChild<QLabel *>(QStringLiteral("r9D06CfImaxWarnLbl")) != nullptr);

        // PState Target MHz + Target mV + RMW [62:22] preservation
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010064u)] = UINT64_C(0x000000014ac00000);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06DetectLogicalCpusSpin"))->setValue(1);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfPStateFreqMhzSpin"))->setValue(5000);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfPStateVidMvSpin"))->setValue(1250);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfPStateApplyBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        const std::uint64_t p0 = h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010064u)];
        QCOMPARE(static_cast<std::uint32_t>(p0 & 0xfffu), static_cast<std::uint32_t>(1000u)); // 5000/5
        QCOMPARE(static_cast<std::uint32_t>((p0 >> 14) & 0xffu), static_cast<std::uint32_t>(201u)); // SVI3 (1250-245)/5
        QCOMPARE(p0 & UINT64_C(0x00000000ffc00000), UINT64_C(0x000000004ac00000)); // Idd preserved!

        // Live R8LiveAmdSmuTransport via GUI on Shimada: SVI3 VID encoding (201, NOT 1250) on opcode 0x28
        // routed to BIOS-SMU mailbox 0x03b10930 / 0x03b1097c / 0x03b109c4 (NOT RSMU 0x03b10924 / 0x03b10a40)!
        panel.setSmuTransport(std::shared_ptr<R8AmdSmuTransport>());
        h.bus->smnWriteLog.clear();
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfOneFreqSpin"))->setValue(5200);
        panel.findChild<QCheckBox *>(QStringLiteral("r9D06CfOneSetVidCheck"))->setChecked(true);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfOneVidSpin"))->setValue(1250);
        panel.findChild<QPushButton *>(QStringLiteral("r9D06CfOneApplyBtn"))->click();
        QCOMPARE(panel.lastError(), 0);
        bool sawEncodedVid201 = false;
        bool sawRawMv1250 = false;
        bool sawOp28 = false;
        bool sawWrongRsmuOp28 = false;
        for (std::size_t i = 0; i < h.bus->smnWriteLog.size(); ++i) {
            if (h.bus->smnWriteLog[i].first == 0x03b109c4u && h.bus->smnWriteLog[i].second == 201u) sawEncodedVid201 = true;
            if (h.bus->smnWriteLog[i].first == 0x03b109c4u && h.bus->smnWriteLog[i].second == 1250u) sawRawMv1250 = true;
            if (h.bus->smnWriteLog[i].first == 0x03b10930u && h.bus->smnWriteLog[i].second == 0x28u) sawOp28 = true;
            if (h.bus->smnWriteLog[i].first == 0x03b10924u && h.bus->smnWriteLog[i].second == 0x28u) sawWrongRsmuOp28 = true;
        }
        QVERIFY(sawEncodedVid201);
        QVERIFY(!sawRawMv1250);
        QVERIFY(sawOp28);
        QVERIFY(!sawWrongRsmuOp28);
    }

    void r13Zen5DualX3dGuiParity() {
        TestHarness h;
        h.bus->pci[MockGuiLowLevelBus::pciKey(0u, 0u, 0u, 0x00u)] = 0x14d81022u; // Granite Ridge
        const std::string brand = "AMD Ryzen 9 9950X3D2 16-Core Processor          ";
        h.bus->cpuidFn = [brand](unsigned cpu, std::uint32_t leaf, std::uint32_t subleaf) -> CpuIdReply {
            if (leaf == 0x00000000u) {
                CpuIdReply r;
                r.words[0] = 0x10u; r.words[1] = 0x68747541u; r.words[3] = 0x69746e65u; r.words[2] = 0x444d4163u;
                return r;
            }
            if (leaf == 0x00000001u) {
                CpuIdReply r; r.words[0] = 0x00b40f40u; r.words[1] = (cpu << 24); return r;
            }
            if (leaf == 0x80000000u) {
                CpuIdReply r; r.words[0] = 0x80000028u; return r;
            }
            if (leaf >= 0x80000002u && leaf <= 0x80000004u) {
                CpuIdReply r;
                const unsigned idx = leaf - 0x80000002u;
                for (unsigned w = 0; w < 4u; ++w) {
                    const std::size_t off = static_cast<std::size_t>(idx * 16u + w * 4u);
                    std::uint32_t word = 0u;
                    for (unsigned b = 0; b < 4u; ++b) {
                        const char ch = (off + b < brand.size()) ? brand[off + b] : '\0';
                        word |= static_cast<std::uint32_t>(static_cast<unsigned char>(ch)) << (b * 8u);
                    }
                    r.words[w] = word;
                }
                return r;
            }
            if (leaf == 0x80000008u) {
                CpuIdReply r; r.words[0] = 0x00003030u; r.words[2] = 15u; return r;
            }
            if (leaf == 0x8000001eu) {
                CpuIdReply r; r.words[0] = cpu; r.words[1] = 0u; return r;
            }
            if (leaf == 0x8000001du) {
                if (subleaf == 0u) { CpuIdReply r; r.words[0] = 1u | (1u << 5); return r; }
                if (subleaf == 1u) { CpuIdReply r; r.words[0] = 2u | (1u << 5); return r; }
                if (subleaf == 2u) { CpuIdReply r; r.words[0] = 3u | (2u << 5); return r; }
                if (subleaf == 3u) {
                    CpuIdReply r;
                    r.words[0] = 115043u; r.words[1] = 62914623u; r.words[2] = 98303u; r.words[3] = 1u;
                    return r;
                }
                return CpuIdReply();
            }
            return CpuIdReply();
        };

        R9D06AmdOcPanel panel(h.ctx);
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        // 1. probePlatformLive preserves CPUID-detected 9950X3D2 topology & dual-V-Cache L3!
        QVERIFY(panel.probePlatformLive());
        QVERIFY(panel.platformContext().isGranite);
        QVERIFY(!panel.platformContext().isRaphael);
        QCOMPARE(panel.platformContext().logicalCpus, 16u);
        QCOMPARE(panel.platformContext().physicalCores, 16u);
        QCOMPARE(panel.platformContext().ccxCount, 2u);
        QCOMPARE(panel.platformContext().l3PerCcdBytes, static_cast<std::uint64_t>(100663296u));
        QCOMPARE(panel.platformContext().l3TotalBytes, static_cast<std::uint64_t>(201326592u));
        QVERIFY(panel.platformContext().isX3d);
        QVERIFY(panel.platformContext().isDualX3d);
        QCOMPARE(QString::fromStdString(panel.platformContext().cpuBrand),
                 QStringLiteral("AMD Ryzen 9 9950X3D2 16-Core Processor"));
        QCOMPARE(panel.findChild<QSpinBox *>(QStringLiteral("r9D06DetectPhysicalCoresSpin"))->value(), 16);
        QVERIFY(panel.statusText().contains(QStringLiteral("isGranite=true")));
        QVERIFY(panel.statusText().contains(QStringLiteral("dualX3d=true")));
        QVERIFY(panel.statusText().contains(QStringLiteral("192MiB")));

        // 2. cfPStateVidSpin_ widened to 0..511 and writes 9-bit VID (bit 32 + bits [21:14])
        auto *vidSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfPStateVidSpin"));
        QVERIFY(vidSpin != nullptr);
        QCOMPARE(vidSpin->maximum(), 511);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06DetectLogicalCpusSpin"))->setValue(1);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfPStateFidSpin"))->setValue(1100);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfPStateFreqMhzSpin"))->setValue(0);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfPStateVidMvSpin"))->setValue(0);
        vidSpin->setValue(260); // 0x104
        QVERIFY(panel.applyCpuFuncPState());
        const std::uint64_t p0Msr = h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010064u)];
        QCOMPARE(static_cast<std::uint32_t>((p0Msr >> 32) & 1u), 1u);
        QCOMPARE(static_cast<std::uint32_t>((p0Msr >> 14) & 0xffu), 4u);

        // 3. decodePercoreCppcOffline passes isZen5 (5500 MHz on 0x800000004ab3444c)
        panel.findChild<QLineEdit *>(QStringLiteral("r9D06CppcP0MsrEdit"))->setText(QStringLiteral("0x800000004ab3444c"));
        panel.findChild<QLineEdit *>(QStringLiteral("r9D06CppcReqMsrEdit"))->setText(QStringLiteral("0x0000ecec"));
        QVERIFY(panel.decodePercoreCppcOffline());
        QCOMPARE(panel.lastCppcState().p0FreqMhz, static_cast<std::uint32_t>(5500u));

        // 4. sampleAmdVfMsrLive & decodeAndPlotAmdVfMsrOffline pass isZen5 (12-bit FID + 9-bit SVI3 VID)
        h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010293u)] = UINT64_C(0x000000010000444c); // 5500 MHz @ 1530 mV
        QVERIFY(panel.sampleAmdVfMsrLive());
        QVERIFY(panel.statusText().contains(QStringLiteral("5500 MHz @ 1530 mV")));
        panel.findChild<QLineEdit *>(QStringLiteral("r9D06AmdVfRawMsrEdit"))->setText(QStringLiteral("0x000000400032844c"));
        QVERIFY(panel.decodeAndPlotAmdVfMsrOffline());
        QVERIFY(panel.statusText().contains(QStringLiteral("5500 MHz @ 1255 mV")));

        // 5. G6 persistent detectTable_ rows for 9950X3D2 dual-X3D & Granite SKU + Flush X3D default
        auto *detTbl = panel.findChild<QTableWidget *>(QStringLiteral("r9D06DetectTable"));
        QVERIFY(detTbl != nullptr);
        QCOMPARE(detTbl->rowCount(), 14);
        QCOMPARE(detTbl->item(9, 0)->text(), QStringLiteral("granite_sku_match"));
        QCOMPARE(detTbl->item(9, 3)->text(), QStringLiteral("true"));
        QCOMPARE(detTbl->item(10, 0)->text(), QStringLiteral("L3 per CCD"));
        QCOMPARE(detTbl->item(10, 1)->text(), QStringLiteral("96 MiB"));
        QCOMPARE(detTbl->item(11, 0)->text(), QStringLiteral("Total L3 (MiB)"));
        QCOMPARE(detTbl->item(11, 1)->text(), QStringLiteral("192 MiB"));
        QCOMPARE(detTbl->item(12, 0)->text(), QStringLiteral("is_x3d"));
        QCOMPARE(detTbl->item(12, 3)->text(), QStringLiteral("true"));
        QCOMPARE(detTbl->item(13, 0)->text(), QStringLiteral("is_dual_x3d"));
        QCOMPARE(detTbl->item(13, 3)->text(), QStringLiteral("true"));
        auto *flushSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfFlushX3dWordsSpin"));
        QVERIFY(flushSpin != nullptr);
        QCOMPARE(flushSpin->value(), static_cast<int>(kAmdX3dFlushDualX3dWords));
    }

    void r15G3G4G5G6ParityAndBugfixes() {
        // --- G3: writePercoreCppcLive selective has* checkboxes & no silent MaxPerf clobber ---
        {
            TestHarness h;
            h.bus->cpuidFn = [](unsigned, std::uint32_t leaf, std::uint32_t) -> CpuIdReply {
                CpuIdReply r;
                if (leaf == 0x00000001u) r.words[0] = 0x00b40f40u; // Zen 5 Family 0x1A
                return r;
            };
            const std::uint64_t hiBits = UINT64_C(0x1234567800000000);
            h.bus->msrs[MockGuiLowLevelBus::msrKey(15u, 0xc0010064u)] = UINT64_C(0x800000004ab3444c); // 5500 MHz
            h.bus->msrs[MockGuiLowLevelBus::msrKey(15u, 0xc00102b3u)] = hiBits | UINT64_C(0x0000abab); // max=171 nom=171 des=0 epp=0

            R9D06AmdOcPanel panel(h.ctx);
            panel.setConfirmHook([](const QString &, const QString &) { return true; });
            auto *cpuSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcCpuSpin"));
            auto *updMax = panel.findChild<QCheckBox *>(QStringLiteral("r9D06CppcUpdateMaxPerfCheck"));
            auto *useMhz = panel.findChild<QCheckBox *>(QStringLiteral("r9D06CppcUseTargetMhzCheck"));
            auto *updNom = panel.findChild<QCheckBox *>(QStringLiteral("r9D06CppcUpdateNomPerfCheck"));
            auto *updDes = panel.findChild<QCheckBox *>(QStringLiteral("r9D06CppcUpdateDesPerfCheck"));
            auto *updEpp = panel.findChild<QCheckBox *>(QStringLiteral("r9D06CppcUpdateEppCheck"));
            auto *mhzSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcTargetMhzSpin"));
            auto *maxSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcMaxPerfSpin"));
            auto *nomSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcNomPerfSpin"));
            auto *desSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcDesPerfSpin"));
            auto *eppSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06CppcEppSpin"));
            auto *writeBtn = panel.findChild<QPushButton *>(QStringLiteral("r9D06CppcWriteBtn"));
            QVERIFY(cpuSpin && updMax && useMhz && updNom && updDes && updEpp &&
                    mhzSpin && maxSpin && nomSpin && desSpin && eppSpin && writeBtn);
            QVERIFY(!useMhz->isChecked()); // unchecked by default so raw MaxPerf is never clobbered!

            cpuSpin->setValue(15);
            panel.findChild<QPushButton *>(QStringLiteral("r9D06CppcReadBtn"))->click();
            QCOMPARE(panel.lastError(), 0);
            QCOMPARE(mhzSpin->value(), 5475);
            QCOMPARE(maxSpin->value(), 171);

            // (a) Edit raw MaxPerf -> 180 while Target MHz stays 5475: MUST write 180 (0xb4), NOT 171!
            maxSpin->setValue(180);
            writeBtn->click();
            QCOMPARE(panel.lastError(), 0);
            QCOMPARE(h.bus->msrs[MockGuiLowLevelBus::msrKey(15u, 0xc00102b3u)], hiBits | UINT64_C(0x0000abb4));

            // (b) Selective EPP-only write: uncheck Max/Nom/Des, leave only Update EPP checked.
            //     Even with stale spinbox values & Use Target MHz checked, maxPerf/nomPerf/desPerf MUST stay intact!
            h.bus->msrs[MockGuiLowLevelBus::msrKey(15u, 0xc00102b3u)] = hiBits | UINT64_C(0x0000abab);
            updMax->setChecked(false);
            useMhz->setChecked(true);
            updNom->setChecked(false);
            updDes->setChecked(false);
            updEpp->setChecked(true);
            mhzSpin->setValue(3000);
            maxSpin->setValue(10);
            nomSpin->setValue(10);
            desSpin->setValue(10);
            eppSpin->setValue(1);
            writeBtn->click();
            QCOMPARE(panel.lastError(), 0);
            QCOMPARE(h.bus->msrs[MockGuiLowLevelBus::msrKey(15u, 0xc00102b3u)], hiBits | UINT64_C(0x0100abab));

            eppSpin->setValue(0);
            writeBtn->click();
            QCOMPARE(panel.lastError(), 0);
            QCOMPARE(h.bus->msrs[MockGuiLowLevelBus::msrKey(15u, 0xc00102b3u)], hiBits | UINT64_C(0x0000abab));

            // (c) Explicit Use Target MHz -> MaxPerf computes & writes quantized maxPerf
            updMax->setChecked(true);
            useMhz->setChecked(true);
            updEpp->setChecked(false);
            mhzSpin->setValue(4500); // (171 * 4500 * 10) / (5500 - 25) = 1405 -> 141 = 0x8d
            writeBtn->click();
            QCOMPARE(panel.lastError(), 0);
            QCOMPARE(h.bus->msrs[MockGuiLowLevelBus::msrKey(15u, 0xc00102b3u)], hiBits | UINT64_C(0x0000ab8d));

            // (d) Validation guards: zero checkboxes checked OR Use Target MHz with 0 MHz -> -EINVAL, 0 MSR writes!
            const int writesBeforeGuard = h.bus->msrWriteOps;
            updMax->setChecked(false);
            updNom->setChecked(false);
            updDes->setChecked(false);
            updEpp->setChecked(false);
            writeBtn->click();
            QCOMPARE(panel.lastError(), -EINVAL);
            QCOMPARE(h.bus->msrWriteOps, writesBeforeGuard);

            updMax->setChecked(true);
            useMhz->setChecked(true);
            mhzSpin->setValue(0);
            writeBtn->click();
            QCOMPARE(panel.lastError(), -EINVAL);
            QCOMPARE(h.bus->msrWriteOps, writesBeforeGuard);
        }

        // --- G4: clkstretch live multi-window delta APERF/MPERF sampling ---
        {
            TestHarness h;
            h.bus->cpuidFn = [](unsigned, std::uint32_t leaf, std::uint32_t) -> CpuIdReply {
                CpuIdReply r;
                if (leaf == 0x00000001u) r.words[0] = 0x00b40f40u; // Zen 5
                return r;
            };
            h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010064u)] = UINT64_C(0x800000004ab3444c); // 5500 MHz
            h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010293u)] = UINT64_C(0x000000400032844c); // 5500 MHz
            h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0x000000e7u)] = ~UINT64_C(0) - UINT64_C(5000);
            h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0x000000e8u)] = ~UINT64_C(0) - UINT64_C(5000);
            h.bus->mperfStep = 100000u;
            h.bus->aperfStep = 95000u; // 5% stretch = 275 MHz

            R9D06AmdOcPanel panel(h.ctx);
            auto *samplesSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06StretchLiveSamplesSpin"));
            auto *intervalSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06StretchLiveIntervalSpin"));
            auto *sampleBtn = panel.findChild<QPushButton *>(QStringLiteral("r9D06StretchSampleLiveBtn"));
            QVERIFY(samplesSpin && intervalSpin && sampleBtn);
            QCOMPARE(samplesSpin->value(), 20);
            QCOMPARE(intervalSpin->value(), 15);
            QCOMPARE(h.bus->readOps, 0); // ZERO ctor I/O!

            intervalSpin->setValue(0);
            sampleBtn->click();
            QCOMPARE(panel.lastError(), 0);
            QCOMPARE(panel.clkStretchDetector().sampleCount(), static_cast<std::size_t>(20u));
            QVERIFY(panel.clkStretchDetector().stretchDetected());
            QVERIFY(std::fabs(panel.clkStretchDetector().averageStretchMhz() - 275.0) < 0.5);

            // Custom 5 windows @ 10 ms -> clock advances 50,000 us, not yet complete
            const std::uint64_t tBefore = h.bus->clk.now;
            samplesSpin->setValue(5);
            intervalSpin->setValue(10);
            sampleBtn->click();
            QCOMPARE(panel.lastError(), 0);
            QCOMPARE(h.bus->clk.now - tBefore, UINT64_C(50000));
            QCOMPARE(panel.clkStretchDetector().sampleCount(), static_cast<std::size_t>(5u));
            QVERIFY(!panel.clkStretchDetector().stretchDetected());

            // Static counters (dMperf == 0) MUST NOT fabricate stretch!
            h.bus->mperfStep = 0u;
            h.bus->aperfStep = 0u;
            h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0x000000e7u)] = 100000u;
            h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0x000000e8u)] = 80000u;
            intervalSpin->setValue(0);
            sampleBtn->click();
            QCOMPARE(panel.lastError(), 0);
            QCOMPARE(panel.clkStretchDetector().sampleCount(), static_cast<std::size_t>(0u));
            QVERIFY(!panel.clkStretchDetector().stretchDetected());
        }

        // --- G5: tr5-fallback routes fchSmb to AMD FCH SMBus (0x0b00), 0 hits to Intel 0xefa0 ---
        {
            std::shared_ptr<MockGuiLowLevelBus> bus(new MockGuiLowLevelBus());
            bus->pci[MockGuiLowLevelBus::pciKey(0u, 0u, 0u, 0x00u)] = 0x14a41022u;    // TR5
            bus->pci[MockGuiLowLevelBus::pciKey(0u, 0x14u, 0u, 0x00u)] = 0x790b1022u; // AMD FCH SMBus
            bus->mem[UINT64_C(0xfed80300)] = UINT64_C(0x00000b00);

            R9PanelLiveContext liveCtx;
            liveCtx.transports = makeR9LiveTransportBundleFromBus(bus);
            liveCtx.suppressDialogs = true;
            QVERIFY(liveCtx.transports.mbSmbConcrete != nullptr);

            R9D06AmdOcPanel panel(liveCtx);
            QCOMPARE(bus->readOps, 0);
            QCOMPARE(bus->writeOps, 0);
            QCOMPARE(bus->intelSmbIoOps, 0);

            panel.setConfirmHook([](const QString &, const QString &) { return true; });
            // First Apply MC Volt (lineEdit_7) -> writes vrm1928(0x40)[p1,0x21] over AMD FCH SMBus!
            panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5_lineEdit_7"))->setText(QStringLiteral("1200"));
            panel.findChild<QPushButton *>(QStringLiteral("r9D06Tr5ApplyFirstBtn"))->click();
            QCOMPARE(panel.lastError(), 0);
            QVERIFY(bus->fchSmbWrites >= 2);
            QCOMPARE(bus->intelSmbIoOps, 0);

            // Second Apply VSOC LL with probe6c -> writes vrm1928(0x40)[p1,0x28] over AMD FCH SMBus!
            const int fchBefore = bus->fchSmbWrites;
            panel.findChild<QCheckBox *>(QStringLiteral("r9D06Tr5Probe6cCheck"))->setChecked(true);
            panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5_lineEdit_9"))->setText(QStringLiteral("4"));
            panel.findChild<QPushButton *>(QStringLiteral("r9D06Tr5ApplySecondBtn"))->click();
            QCOMPARE(panel.lastError(), 0);
            QVERIFY(bus->fchSmbWrites > fchBefore);
            QCOMPARE(bus->intelSmbIoOps, 0);

            // BCLK Apply on live AMD host -> 0 Intel 0xefa0 hits
            panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5BclkClk1Edit"))->setText(QStringLiteral("102.5"));
            panel.findChild<QPushButton *>(QStringLiteral("r9D06Tr5ApplyBclkBtn"))->click();
            QCOMPARE(panel.lastError(), 0);
            QCOMPARE(bus->intelSmbIoOps, 0);

            // Negative guard: live AMD host with FCH SMBus absent MUST fail -ENODEV with 0 Intel 0xefa0 hits!
            std::shared_ptr<MockGuiLowLevelBus> busNoFch(new MockGuiLowLevelBus());
            busNoFch->pci[MockGuiLowLevelBus::pciKey(0u, 0u, 0u, 0x00u)] = 0x14d81022u;
            busNoFch->pci[MockGuiLowLevelBus::pciKey(0u, 0x14u, 0u, 0x00u)] = 0xffffffffu;
            R9PanelLiveContext noFchCtx;
            noFchCtx.transports = makeR9LiveTransportBundleFromBus(busNoFch);
            noFchCtx.suppressDialogs = true;
            R9D06AmdOcPanel noFchPanel(noFchCtx);
            noFchPanel.setConfirmHook([](const QString &, const QString &) { return true; });
            noFchPanel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5_lineEdit_7"))->setText(QStringLiteral("1200"));
            QVERIFY(!noFchPanel.applyTr5FirstLive());
            QCOMPARE(noFchPanel.lastError(), -ENODEV);
            QCOMPARE(busNoFch->intelSmbIoOps, 0);
            QVERIFY(!noFchPanel.applyTr5SecondLive());
            QCOMPARE(noFchPanel.lastError(), -ENODEV);
            QCOMPARE(busNoFch->intelSmbIoOps, 0);
            QVERIFY(!noFchPanel.applyTr5BclkLive());
            QCOMPARE(noFchPanel.lastError(), -ENODEV);
            QCOMPARE(busNoFch->intelSmbIoOps, 0);
        }

        // --- G6: readLinuxCpuTopology, explicit offline --zen5 toggles & standalone Flush X3D Cache ---
        {
            TestHarness h;
            h.bus->pci[MockGuiLowLevelBus::pciKey(0u, 0u, 0u, 0x00u)] = 0x14d81022u; // AM5
            h.bus->cpuidFn = [](unsigned, std::uint32_t leaf, std::uint32_t) -> CpuIdReply {
                CpuIdReply r;
                if (leaf == 0x00000001u) r.words[0] = 0x00b40f40u; // Zen 5 Granite
                return r;
            };

            // (a) Linux sysfs topology wiring via setLinuxSysCpuRoot (32 logical / 16 physical / 2 CCX)
            QTemporaryDir sysCpuDir;
            QVERIFY(sysCpuDir.isValid());
            {
                QFile fOnline(sysCpuDir.filePath(QStringLiteral("online")));
                QVERIFY(fOnline.open(QIODevice::WriteOnly | QIODevice::Truncate));
                fOnline.write("0-31\n");
                fOnline.close();
                for (int cpu = 0; cpu < 32; ++cpu) {
                    const QString topoDir = sysCpuDir.filePath(QStringLiteral("cpu%1/topology").arg(cpu));
                    QVERIFY(QDir().mkpath(topoDir));
                    QFile fPkg(topoDir + QStringLiteral("/physical_package_id"));
                    QVERIFY(fPkg.open(QIODevice::WriteOnly | QIODevice::Truncate));
                    fPkg.write("0\n");
                    QFile fCore(topoDir + QStringLiteral("/core_id"));
                    QVERIFY(fCore.open(QIODevice::WriteOnly | QIODevice::Truncate));
                    fCore.write(QByteArray::number(cpu % 16) + "\n");
                }
            }

            R9D06AmdOcPanel panel(h.ctx);
            // Default standalone Flush X3D words = recommendedFlushCacheX3dWords (26000000)
            auto *flushSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfFlushX3dWordsSpin"));
            auto *flushBtn = panel.findChild<QPushButton *>(QStringLiteral("r9D06CfFlushX3dBtn"));
            auto *flushLbl = panel.findChild<QLabel *>(QStringLiteral("r9D06CfFlushX3dLbl"));
            QVERIFY(flushSpin && flushBtn && flushLbl);
            QCOMPARE(flushSpin->value(), static_cast<int>(kAmdX3dFlushElfDefaultWords));

            // Execute standalone Flush X3D Cache with bounded test size (2048 words)
            flushSpin->setValue(2048);
            flushBtn->click();
            QCOMPARE(panel.lastError(), 0);
            QVERIFY(flushLbl->text().contains(QStringLiteral("2048 words")));
            QVERIFY(flushLbl->text().contains(QStringLiteral("checksum=0x")));

            // Explicit offline --zen5 toggles work independently of Tab 0 checkboxes!
            auto *cppcZen5 = panel.findChild<QCheckBox *>(QStringLiteral("r9D06CppcOfflineZen5Check"));
            auto *vfZen5 = panel.findChild<QCheckBox *>(QStringLiteral("r9D06AmdVfOfflineZen5Check"));
            QVERIFY(cppcZen5 && vfZen5);
            QVERIFY(!cppcZen5->isChecked());
            QVERIFY(!vfZen5->isChecked());

            panel.findChild<QLineEdit *>(QStringLiteral("r9D06CppcP0MsrEdit"))->setText(QStringLiteral("0x800000004ab44438"));
            panel.findChild<QLineEdit *>(QStringLiteral("r9D06CppcReqMsrEdit"))->setText(QStringLiteral("0x8000a6a6"));
            QVERIFY(panel.decodePercoreCppcOffline());
            QCOMPARE(panel.lastCppcState().p0FreqMhz, static_cast<std::uint32_t>(2800u));
            cppcZen5->setChecked(true);
            QVERIFY(panel.decodePercoreCppcOffline());
            QCOMPARE(panel.lastCppcState().p0FreqMhz, static_cast<std::uint32_t>(5400u));

            panel.findChild<QLineEdit *>(QStringLiteral("r9D06AmdVfRawMsrEdit"))->setText(QStringLiteral("0x00000040002e8438"));
            QVERIFY(panel.decodeAndPlotAmdVfMsrOffline());
            QVERIFY(panel.statusText().contains(QStringLiteral("2800 MHz @ 1175 mV")));
            vfZen5->setChecked(true);
            QVERIFY(panel.decodeAndPlotAmdVfMsrOffline());
            QVERIFY(panel.statusText().contains(QStringLiteral("5400 MHz @ 1175 mV")));

            // Probe with Linux sysfs CPU root override
            panel.setLinuxSysCpuRoot(sysCpuDir.path());
            QVERIFY(panel.probePlatformLive());
            QCOMPARE(panel.platformContext().logicalCpus, 32u);
            QCOMPARE(panel.platformContext().physicalCores, 16u);
            QCOMPARE(panel.platformContext().ccxCount, 2u);
        }
    }

    void r16AmdOnlyEnodevGuardsAndIntelCcxZero() {
        auto makeVendorLeaf0 = [](const char vendor[12]) -> CpuIdReply {
            CpuIdReply r;
            r.words[0] = 0x16u;
            auto pack4 = [](const char *p) -> std::uint32_t {
                return static_cast<std::uint32_t>(static_cast<unsigned char>(p[0])) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(p[1])) << 8) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(p[2])) << 16) |
                       (static_cast<std::uint32_t>(static_cast<unsigned char>(p[3])) << 24);
            };
            r.words[1] = pack4(vendor + 0);
            r.words[3] = pack4(vendor + 4);
            r.words[2] = pack4(vendor + 8);
            return r;
        };

        // --- 1. Intel 26C host: ZERO ctor I/O, detectCcxCountSpin range [0,16] init 2, probe sets ccx_count == 0 ---
        {
            TestHarness h;
            h.bus->pci[MockGuiLowLevelBus::pciKey(0u, 0u, 0u, 0x00u)] = 0x34518086u; // Intel host bridge
            const CpuIdReply intelLeaf0 = makeVendorLeaf0("GenuineIntel");
            h.bus->cpuidFn = [intelLeaf0](unsigned, std::uint32_t leaf, std::uint32_t) -> CpuIdReply {
                if (leaf == 0x00000000u) return intelLeaf0;
                if (leaf == 0x00000001u) {
                    CpuIdReply r;
                    r.words[0] = 0x000806f8u;
                    return r;
                }
                return CpuIdReply();
            };

            QTemporaryDir sysCpuDir;
            QVERIFY(sysCpuDir.isValid());
            {
                QFile fOnline(sysCpuDir.filePath(QStringLiteral("online")));
                QVERIFY(fOnline.open(QIODevice::WriteOnly | QIODevice::Truncate));
                fOnline.write("0-51\n");
                fOnline.close();
                for (int cpu = 0; cpu < 52; ++cpu) {
                    const QString topoDir = sysCpuDir.filePath(QStringLiteral("cpu%1/topology").arg(cpu));
                    QVERIFY(QDir().mkpath(topoDir));
                    QFile fPkg(topoDir + QStringLiteral("/physical_package_id"));
                    QVERIFY(fPkg.open(QIODevice::WriteOnly | QIODevice::Truncate));
                    fPkg.write("0\n");
                    QFile fCore(topoDir + QStringLiteral("/core_id"));
                    QVERIFY(fCore.open(QIODevice::WriteOnly | QIODevice::Truncate));
                    fCore.write(QByteArray::number(cpu % 26) + "\n");
                }
            }

            R9D06AmdOcPanel panel(h.ctx);
            panel.setSmuTransport(h.smu);

            // ZERO constructor I/O (not even cpuid!)
            QCOMPARE(h.bus->cpuidCalls, 0);
            QCOMPARE(h.bus->readOps, 0);
            QCOMPARE(h.bus->writeOps, 0);
            QCOMPARE(h.ec->readOps, 0);
            QCOMPARE(h.ec->writeOps, 0);
            QCOMPARE(h.smb0->readOps, 0);
            QCOMPARE(h.smb0->writeOps, 0);
            QCOMPARE(h.smb1->readOps, 0);
            QCOMPARE(h.smb1->writeOps, 0);
            QCOMPARE(h.smu->totalWrites, 0);

            auto *ccxSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D06DetectCcxCountSpin"));
            QVERIFY(ccxSpin != nullptr);
            QCOMPARE(ccxSpin->minimum(), 0);
            QCOMPARE(ccxSpin->maximum(), 16);
            QCOMPARE(ccxSpin->value(), 2);

            // probePlatformLive is EXEMPT and sets ccxCount == 0 on 26C Intel (not 7!)
            panel.setLinuxSysCpuRoot(sysCpuDir.path());
            QVERIFY(panel.probePlatformLive());
            QCOMPARE(panel.platformContext().isAmd, false);
            QCOMPARE(panel.platformContext().logicalCpus, 52u);
            QCOMPARE(panel.platformContext().physicalCores, 26u);
            QCOMPARE(panel.platformContext().ccxCount, 0u);
            QCOMPARE(ccxSpin->value(), 0);

            // Cancelled write confirmation runs BEFORE r9RequireAmdLiveHost -> 0 CPUID & 0 bus ops!
            panel.setConfirmHook([](const QString &, const QString &) { return false; });
            const int cpuidBeforeCancel = h.bus->cpuidCalls;
            const int busReadBeforeCancel = h.bus->readOps;
            const int busWriteBeforeCancel = h.bus->writeOps;
            QVERIFY(!panel.applyCpuFuncLimits());
            QCOMPARE(panel.lastError(), -ECANCELED);
            QVERIFY(!panel.applyCpuFuncPerfBias());
            QCOMPARE(panel.lastError(), -ECANCELED);
            QVERIFY(!panel.writePercoreCppcLive());
            QCOMPARE(panel.lastError(), -ECANCELED);
            QVERIFY(!panel.applyTr5FirstLive());
            QCOMPARE(panel.lastError(), -ECANCELED);
            QVERIFY(!panel.applyRwEcramWriteLive());
            QCOMPARE(panel.lastError(), -ECANCELED);
            QCOMPARE(h.bus->cpuidCalls, cpuidBeforeCancel);
            QCOMPARE(h.bus->readOps, busReadBeforeCancel);
            QCOMPARE(h.bus->writeOps, busWriteBeforeCancel);
            QCOMPARE(h.smu->totalWrites, 0);

            // --- 2. Confirmed writes & live reads: ALL 32 live slots refused with -ENODEV & 0 HW ops ---
            panel.setConfirmHook([](const QString &, const QString &) { return true; });
            // Ensure valid non-empty inputs for slots that validate inputs before confirmWrite
            panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5_lineEdit"))->setText(QStringLiteral("1200"));
            panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5_lineEdit_8"))->setText(QStringLiteral("4"));
            panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5BclkClk1Edit"))->setText(QStringLiteral("101.0"));
            panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5EcramOffEdit"))->setText(QStringLiteral("0x21"));
            panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5EcramValEdit"))->setText(QStringLiteral("0x3c"));
            panel.findChild<QLineEdit *>(QStringLiteral("r9D06Tr5EcramBankEdit"))->setText(QStringLiteral("0x02"));
            panel.findChild<QSpinBox *>(QStringLiteral("r9D06StretchLiveIntervalSpin"))->setValue(0);

            const int rBefore = h.bus->readOps;
            const int wBefore = h.bus->writeOps;

            auto assertRefused = [&](bool ok) {
                QVERIFY(!ok);
                QCOMPARE(panel.lastError(), -ENODEV);
                QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));
                QVERIFY(panel.statusText().contains(QStringLiteral("GenuineIntel")));
            };

            assertRefused(panel.readStrixHaloPmLive());          // 1
            assertRefused(panel.applyCpuFuncLimits());           // 2
            assertRefused(panel.applyCpuFuncOcEnable3());        // 3
            assertRefused(panel.readCpuFuncImaxWarn());          // 4
            assertRefused(panel.applyCpuFuncTdcThm());           // 5
            assertRefused(panel.applyCpuFuncCurveOpt());         // 6
            assertRefused(panel.applyCpuFuncFmax());             // 7
            assertRefused(panel.toggleCpuFuncDynamicMem());      // 8
            assertRefused(panel.applyCpuFuncOneCoreValid());     // 9
            assertRefused(panel.sendCpuFuncSmnMailbox());        // 10
            assertRefused(panel.triggerCpuFuncHotkey());         // 11
            assertRefused(panel.applyCpuFuncPerfBias());         // 12
            assertRefused(panel.applyCpuFuncSkewRatios());       // 13
            assertRefused(panel.applyCpuFuncCcxProfile());       // 14
            assertRefused(panel.readCpuFuncFchBclk());           // 15
            assertRefused(panel.applyCpuFuncFchBclk());          // 16
            assertRefused(panel.applyCpuFuncPState());           // 17
            assertRefused(panel.applyCpuFuncSmuio());            // 18
            panel.findChild<QCheckBox *>(QStringLiteral("r9D06CfSmbWriteCheck"))->setChecked(false);
            assertRefused(panel.runCpuFuncSmbusOp());            // 19 (read)
            panel.findChild<QCheckBox *>(QStringLiteral("r9D06CfSmbWriteCheck"))->setChecked(true);
            assertRefused(panel.runCpuFuncSmbusOp());            // 19 (write)
            assertRefused(panel.applyCpuFuncAsusDram());         // 20
            assertRefused(panel.readPercoreCppcLive());          // 21
            assertRefused(panel.writePercoreCppcLive());         // 22
            panel.startClkStretch();
            QCOMPARE(panel.clkStretchDetector().state(), ClkStretchDetector::State::Sampling);
            assertRefused(panel.sampleClkStretchLive());         // 23
            QCOMPARE(panel.clkStretchDetector().state(), ClkStretchDetector::State::Stopped);
            assertRefused(panel.stepSlipGovernorLive());         // 24
            assertRefused(panel.evaluateByCoreLive());           // 25
            assertRefused(panel.stepXfrTempGuardLive());         // 26
            // 27: closeXfrSimAction allowed offline when ocEnabled==false, refused when ocEnabled==true
            QVERIFY(!panel.xfrSimState().ocEnabled);
            QVERIFY(panel.closeXfrSimAction());
            QCOMPARE(panel.lastError(), 0);
            assertRefused(panel.sampleAmdVfMsrLive());           // 28
            assertRefused(panel.applyTr5FirstLive());            // 29
            assertRefused(panel.applyTr5SecondLive());           // 30
            assertRefused(panel.applyTr5BclkLive());             // 31
            assertRefused(panel.applyRwEcramWriteLive());        // 32

            // Literally ZERO non-CPUID hardware ops across all 32 live slots!
            QCOMPARE(h.bus->readOps, rBefore);
            QCOMPARE(h.bus->writeOps, wBefore);
            QCOMPARE(h.ec->readOps, 0);
            QCOMPARE(h.ec->writeOps, 0);
            QCOMPARE(h.smb0->readOps, 0);
            QCOMPARE(h.smb0->writeOps, 0);
            QCOMPARE(h.smb1->readOps, 0);
            QCOMPARE(h.smb1->writeOps, 0);
            QCOMPARE(h.smu->totalWrites, 0);

            // --- 3. Exempt offline slots stay allowed on GenuineIntel ---
            panel.auditLaunchSlots();
            QCOMPARE(panel.lastError(), 0);
            panel.previewCpuFuncPerfBias();
            QCOMPARE(panel.lastError(), 0);
            panel.findChild<QSpinBox *>(QStringLiteral("r9D06CfFlushX3dWordsSpin"))->setValue(1024);
            QVERIFY(panel.flushCpuFuncX3dCache());
            QCOMPARE(panel.lastError(), 0);
            QVERIFY(panel.decodePercoreCppcOffline());
            QVERIFY(panel.decodeAndPlotAmdVfMsrOffline());
            panel.evaluateXfrModelsOffline();
            QCOMPARE(panel.lastError(), 0);
            panel.loadSyntheticGraniteZeroTable();
            QCOMPARE(panel.lastError(), 0);
            panel.showMbec1405Boundaries();
            QCOMPARE(panel.lastError(), 0);
        }

        // --- 4. HygonGenuine host is ALLOWED for live GUI slots ---
        {
            TestHarness h;
            const CpuIdReply hygonLeaf0 = makeVendorLeaf0("HygonGenuine");
            h.bus->cpuidFn = [hygonLeaf0](unsigned, std::uint32_t leaf, std::uint32_t) -> CpuIdReply {
                if (leaf == 0x00000000u) return hygonLeaf0;
                if (leaf == 0x00000001u) {
                    CpuIdReply r;
                    r.words[0] = 0x00900f00u;
                    return r;
                }
                return CpuIdReply();
            };
            h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010064u)] = (8u << 8) | 0xa0u; // 4000 MHz
            h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc00102b3u)] = (166u << 8) | 166u;
            h.bus->msrs[MockGuiLowLevelBus::msrKey(0u, 0xc0010293u)] = (0x40u << 14) | (8u << 8) | 0xa0u;

            R9D06AmdOcPanel panel(h.ctx);
            panel.setSmuTransport(h.smu);
            panel.setConfirmHook([](const QString &, const QString &) { return true; });

            QVERIFY(panel.readStrixHaloPmLive());
            QCOMPARE(panel.lastError(), 0);
            QVERIFY(panel.readPercoreCppcLive());
            QCOMPARE(panel.lastError(), 0);
            QVERIFY(panel.sampleAmdVfMsrLive());
            QCOMPARE(panel.lastError(), 0);
            QVERIFY(panel.applyCpuFuncLimits());
            QCOMPARE(panel.lastError(), 0);
            QVERIFY(h.smu->totalWrites > 0);

            // Also verify closeXfrSimAction() when ocEnabled==true: enable on Hygon, then refuse on Intel!
            panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D06XfrTempSpin"))->setValue(75.0);
            QVERIFY(panel.stepXfrTempGuardLive());
            QVERIFY(panel.xfrSimState().ocEnabled);
            const CpuIdReply intelLeaf0 = makeVendorLeaf0("GenuineIntel");
            h.bus->cpuidFn = [intelLeaf0](unsigned, std::uint32_t leaf, std::uint32_t) -> CpuIdReply {
                return (leaf == 0x00000000u) ? intelLeaf0 : CpuIdReply();
            };
            const int smuWritesBeforeClose = h.smu->totalWrites;
            const int cpuidBeforeCloseCancel = h.bus->cpuidCalls;
            panel.setConfirmHook([](const QString &, const QString &) { return false; });
            QVERIFY(!panel.closeXfrSimAction());
            QCOMPARE(panel.lastError(), -ECANCELED);
            QCOMPARE(h.bus->cpuidCalls, cpuidBeforeCloseCancel);
            QCOMPARE(h.smu->totalWrites, smuWritesBeforeClose);
            panel.setConfirmHook([](const QString &, const QString &) { return true; });
            QVERIFY(!panel.closeXfrSimAction());
            QCOMPARE(panel.lastError(), -ENODEV);
            QVERIFY(panel.statusText().contains(QStringLiteral("-ENODEV")));
            QVERIFY(panel.statusText().contains(QStringLiteral("GenuineIntel")));
            QCOMPARE(h.smu->totalWrites, smuWritesBeforeClose);
        }
    }
};

QTEST_MAIN(R9D06GuiTest)
#include "r9_d06_gui_test.moc"
