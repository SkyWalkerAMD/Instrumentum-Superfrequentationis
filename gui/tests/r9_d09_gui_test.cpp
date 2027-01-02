// SPDX-License-Identifier: GPL-2.0-only
#include "r9_d09_octvb_vf_widget.h"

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
#include <QtTest>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

using namespace octool::core;
using namespace octool::gui;

namespace {

class VirtualS05Clock final : public R8Clock {
public:
    std::uint64_t now = 0;
    std::size_t delayCalls = 0;
    std::uint64_t totalDelayUs = 0;

    std::uint64_t nowUs() const override { return now; }
    int delayUs(std::uint32_t us) override {
        ++delayCalls;
        totalDelayUs += us;
        now += us;
        return 0;
    }
};

struct GuiOcmbWriteLog {
    unsigned cpu;
    std::uint32_t cmdHi;
    std::uint32_t dataLo;
};

class GuiMockS05Bus final : public R8LowLevelBus {
public:
    VirtualS05Clock clk;
    std::atomic<unsigned> totalOps{0u};
    std::atomic<unsigned> hwBusOps{0u};
    std::atomic<unsigned> cpuidOps{0u};
    std::atomic<unsigned> pciOps{0u};
    bool simulateAuthenticAmd = false;
    std::uint32_t cpuidLeaf1Eax = 0u;
    std::uint32_t ocmbCaps01 = 0u;
    std::uint8_t ocmbCaps01Status = 0u;
    std::uint8_t legacyVfMissStatus = 1u;
    bool octvbSupported = true;
    std::uint32_t ocmbMisc18 = 0u;
    std::uint32_t ocmbPerCore14 = 0u;
    std::uint32_t ocmbBclkKhz = 100250u;
    std::uint32_t lastOcmbDataLo = 0u;
    std::uint8_t lastOcmbStatus = 0u;
    std::uint32_t lastPcodeCmd = 0u;

    std::vector<GuiOcmbWriteLog> ocmbWrites;
    std::map<std::uint32_t, std::uint32_t> legacyOctvb;
    std::map<std::uint32_t, std::uint32_t> arlOctvb;
    std::map<std::uint32_t, std::uint32_t> nvlTrlOctvb;
    std::map<std::uint32_t, std::uint32_t> nvlPcOctvb;
    std::map<std::uint32_t, std::uint32_t> legacyVfPoints;
    std::map<std::uint32_t, std::uint32_t> nvlVfPoints;
    std::map<std::uint32_t, std::uint32_t> nvlTurboLimits;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint32_t> perCoreRatioLimits;
    std::map<std::uint32_t, std::uint32_t> pcodeData;
    std::map<std::pair<unsigned, std::uint32_t>, std::uint64_t> msrs;
    std::map<std::uint16_t, std::uint32_t> pciHost;

    std::map<int, std::uint64_t> perfStatusByRatio;
    std::map<int, std::uint64_t> pll196ByRatio;
    std::map<int, std::uint64_t> ring621ByRatio;
    int lastWrittenRatio = 0;
    int lastWrittenRingRatio = 0;

    int checkpoint() const override { return 0; }
    R8Clock &clock() override { return clk; }

    int ioRead(std::uint16_t, int, std::uint32_t &out) override {
        totalOps.fetch_add(1u);
        hwBusOps.fetch_add(1u);
        out = 0u;
        return 0;
    }
    int ioWrite(std::uint16_t, int, std::uint32_t) override {
        totalOps.fetch_add(1u);
        hwBusOps.fetch_add(1u);
        return 0;
    }
    int ecRead(std::uint8_t, std::uint8_t &out) override {
        totalOps.fetch_add(1u);
        hwBusOps.fetch_add(1u);
        out = 0u;
        return 0;
    }
    int ecWrite(std::uint8_t, std::uint8_t) override {
        totalOps.fetch_add(1u);
        hwBusOps.fetch_add(1u);
        return 0;
    }
    int memRead(std::uint64_t, int, std::uint64_t &out) override {
        totalOps.fetch_add(1u);
        hwBusOps.fetch_add(1u);
        out = 0u;
        return 0;
    }
    int memWrite(std::uint64_t, int, std::uint64_t) override {
        totalOps.fetch_add(1u);
        hwBusOps.fetch_add(1u);
        return 0;
    }
    int pciRead(unsigned, unsigned, unsigned, std::uint16_t off, int, std::uint32_t &out) override {
        totalOps.fetch_add(1u);
        hwBusOps.fetch_add(1u);
        pciOps.fetch_add(1u);
        const auto it = pciHost.find(off);
        out = (it == pciHost.end()) ? 0u : it->second;
        return 0;
    }
    int pciWrite(unsigned, unsigned, unsigned, std::uint16_t off, int, std::uint32_t value) override {
        totalOps.fetch_add(1u);
        hwBusOps.fetch_add(1u);
        pciOps.fetch_add(1u);
        pciHost[off] = value;
        return 0;
    }
    CpuIdReply cpuid(unsigned, std::uint32_t leaf, std::uint32_t) override {
        totalOps.fetch_add(1u);
        cpuidOps.fetch_add(1u);
        CpuIdReply r;
        if (simulateAuthenticAmd && leaf == 0u) {
            r.words[0] = 0x00000010u;
            r.words[1] = 0x68747541u; // "Auth"
            r.words[2] = 0x444d4163u; // "cAMD"
            r.words[3] = 0x69746e65u; // "enti"
        } else if (!simulateAuthenticAmd && cpuidLeaf1Eax != 0u) {
            if (leaf == 0u) {
                r.words[0] = 0x00000020u;
                r.words[1] = 0x756e6547u; // "Genu"
                r.words[2] = 0x6c65746eu; // "ntel"
                r.words[3] = 0x49656e69u; // "ineI"
            } else if (leaf == 1u) {
                r.words[0] = cpuidLeaf1Eax;
            }
        }
        return r;
    }

    int msrWrite(unsigned cpu, std::uint32_t reg, std::uint64_t value) override {
        totalOps.fetch_add(1u);
        hwBusOps.fetch_add(1u);
        if (reg == 0x150u) {
            handleOcmbWrite(cpu,
                            static_cast<std::uint32_t>((value >> 32) & 0xffffffffu),
                            static_cast<std::uint32_t>(value & 0xffffffffu));
            return 0;
        }
        if (reg == 0x607u) {
            lastPcodeCmd = static_cast<std::uint32_t>(value & 0xffffffffu);
            return 0;
        }
        if (reg == 0x199u) {
            lastWrittenRatio = static_cast<int>((value >> 8) & 0xffu);
        }
        if (reg == 0x620u) {
            lastWrittenRingRatio = static_cast<int>(value & 0x7fu);
        }
        msrs[std::make_pair(cpu, reg)] = value;
        return 0;
    }

    int msrRead(unsigned cpu, std::uint32_t reg, std::uint64_t &out) override {
        totalOps.fetch_add(1u);
        hwBusOps.fetch_add(1u);
        if (reg == 0x150u) {
            out = (static_cast<std::uint64_t>(lastOcmbStatus) << 32) | lastOcmbDataLo;
            return 0;
        }
        if (reg == 0x608u) {
            const auto it = pcodeData.find(lastPcodeCmd);
            out = (it == pcodeData.end()) ? 0u : it->second;
            return 0;
        }
        if (reg == 0x198u && perfStatusByRatio.count(lastWrittenRatio) != 0u) {
            out = perfStatusByRatio[lastWrittenRatio];
            return 0;
        }
        if (reg == 0x196u && pll196ByRatio.count(lastWrittenRatio) != 0u) {
            out = pll196ByRatio[lastWrittenRatio];
            return 0;
        }
        if (reg == 0x621u && ring621ByRatio.count(lastWrittenRingRatio) != 0u) {
            out = ring621ByRatio[lastWrittenRingRatio];
            return 0;
        }
        auto it = msrs.find(std::make_pair(cpu, reg));
        if (it == msrs.end() && cpu != 0u) {
            it = msrs.find(std::make_pair(0u, reg));
        }
        out = (it == msrs.end()) ? 0u : it->second;
        return 0;
    }

private:
    void handleOcmbWrite(unsigned cpu, std::uint32_t cmdHi, std::uint32_t dataLo) {
        ocmbWrites.push_back(GuiOcmbWriteLog{cpu, cmdHi, dataLo});
        lastOcmbDataLo = 0u;
        lastOcmbStatus = 0u;

        const std::uint8_t op = static_cast<std::uint8_t>(cmdHi & 0xffu);
        if (op == 0x01u) {
            lastOcmbStatus = ocmbCaps01Status;
            lastOcmbDataLo = ocmbCaps01;
            return;
        }
        if (op == 0x05u) {
            lastOcmbDataLo = ocmbBclkKhz;
            return;
        }
        if (op == 0x14u) {
            lastOcmbDataLo = ocmbPerCore14;
            return;
        }
        if (op == 0x15u) {
            ocmbPerCore14 = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x18u) {
            lastOcmbDataLo = ocmbMisc18;
            return;
        }
        if (op == 0x19u) {
            ocmbMisc18 = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x2au) {
            const std::uint32_t isEcore = (cmdHi >> 26) & 1u;
            const std::uint32_t cu = (cmdHi >> 21) & 0x7u;
            const std::uint32_t slot = (cmdHi >> 8) & 0x1fu;
            const auto it = nvlTurboLimits.find((isEcore << 16) | (cu << 8) | slot);
            lastOcmbDataLo = (it == nvlTurboLimits.end()) ? 0u : it->second;
            return;
        }
        if (op == 0x2bu) {
            const std::uint32_t isEcore = (cmdHi >> 26) & 1u;
            const std::uint32_t cu = (cmdHi >> 21) & 0x7u;
            const std::uint32_t slot = (cmdHi >> 8) & 0x1fu;
            nvlTurboLimits[(isEcore << 16) | (cu << 8) | slot] = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x1cu) {
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            const auto it = perCoreRatioLimits.find(std::make_pair(cpu, cid));
            lastOcmbDataLo = (it == perCoreRatioLimits.end()) ? 0u : it->second;
            return;
        }
        if (op == 0x1du) {
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            perCoreRatioLimits[std::make_pair(cpu, cid)] = dataLo;
            lastOcmbDataLo = dataLo;
            return;
        }
        if (op == 0x24u) {
            if (cmdHi == 0x80000124u) {
                if (!octvbSupported) {
                    lastOcmbStatus = 1u;
                    return;
                }
                const auto it = legacyOctvb.find(1u);
                lastOcmbDataLo = (it == legacyOctvb.end()) ? 0u : it->second;
                lastOcmbStatus = 0u;
                return;
            }
            if ((cmdHi & 0x04000000u) != 0u) {
                const std::uint32_t cu = (cmdHi & 0x00200000u) ? 1u : 0u;
                const std::uint32_t isB = (cmdHi & 0x10000000u) ? 1u : 0u;
                const std::uint32_t idx = (cmdHi >> 8) & 0x1fu;
                const auto it = nvlTrlOctvb.find((cu << 16) | (isB << 8) | idx);
                if (it == nvlTrlOctvb.end()) { lastOcmbStatus = 1u; return; }
                lastOcmbDataLo = it->second;
                return;
            }
            const std::uint32_t core = (cmdHi >> 16) & 0xffu;
            const std::uint32_t idx = (cmdHi >> 8) & 0xffu;
            const auto it = legacyOctvb.find((core << 8) | idx);
            if (it == legacyOctvb.end()) { lastOcmbStatus = 1u; return; }
            lastOcmbDataLo = it->second;
            return;
        }
        if (op == 0x25u) {
            if ((cmdHi & 0x04000000u) != 0u) {
                const std::uint32_t cu = (cmdHi & 0x00200000u) ? 1u : 0u;
                const std::uint32_t isB = (cmdHi & 0x10000000u) ? 1u : 0u;
                const std::uint32_t idx = (cmdHi >> 8) & 0x1fu;
                nvlTrlOctvb[(cu << 16) | (isB << 8) | idx] = dataLo;
                return;
            }
            const std::uint32_t core = (cmdHi >> 16) & 0xffu;
            const std::uint32_t idx = (cmdHi >> 8) & 0xffu;
            legacyOctvb[(core << 8) | idx] = dataLo;
            return;
        }
        if (op == 0x10u) {
            const std::uint32_t pt = (cmdHi >> 16) & 0xffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0xffu;
            const auto it = legacyVfPoints.find((cpu << 16) | (dom << 8) | pt);
            if (it == legacyVfPoints.end()) { lastOcmbStatus = legacyVfMissStatus; return; }
            lastOcmbDataLo = it->second;
            return;
        }
        if (op == 0x11u) {
            const std::uint32_t pt = (cmdHi >> 16) & 0xffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0xffu;
            legacyVfPoints[(cpu << 16) | (dom << 8) | pt] = dataLo;
            return;
        }
        if (op == 0x32u) {
            const std::uint32_t pt = (cmdHi >> 27) & 0xfu;
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0x1fu;
            const auto it = nvlVfPoints.find((cid << 16) | (dom << 8) | pt);
            if (it == nvlVfPoints.end()) { lastOcmbStatus = 1u; return; }
            lastOcmbDataLo = it->second;
            return;
        }
        if (op == 0x33u) {
            const std::uint32_t pt = (cmdHi >> 27) & 0xfu;
            const std::uint32_t cid = (cmdHi >> 13) & 0x1fffu;
            const std::uint32_t dom = (cmdHi >> 8) & 0x1fu;
            const std::uint32_t key = (cid << 16) | (dom << 8) | pt;
            nvlVfPoints[key] = (nvlVfPoints[key] & 0x001fffffu) | (dataLo & 0xffe00000u);
            return;
        }
    }
};

R9PanelLiveContext makeMockContext(const std::shared_ptr<GuiMockS05Bus> &bus) {
    R9PanelLiveContext ctx;
    ctx.transports = makeR9LiveTransportBundleFromBus(bus);
    ctx.initialCpu = 0u;
    ctx.suppressDialogs = true;
    return ctx;
}

void selectComboData(QComboBox *combo, int value) {
    QVERIFY(combo != nullptr);
    for (int i = 0; i < combo->count(); ++i) {
        if (combo->itemData(i).toInt() == value) {
            combo->setCurrentIndex(i);
            return;
        }
    }
    QFAIL("Combo data value not found");
}

} // namespace

class R9D09GuiTest : public QObject {
    Q_OBJECT
private slots:
    void catalogParityAndZeroIoConstructor() {
        const R9ParityEntry *entry = findR9ParityByFeatureId("r9.d09.octvb_vf");
        QVERIFY(entry != nullptr);
        QCOMPARE(QString::fromStdString(entry->guiObjectName), QStringLiteral("r9D09OctvbVfPanel"));
        QCOMPARE(QString::fromStdString(entry->cliCommand), QStringLiteral("r9-octvb-vf"));
        QCOMPARE(static_cast<int>(entry->cliSubcommands.size()), 9);
        QCOMPARE(entry->safety, R9WriteSafety::ExplicitApplyConfirm);

        auto bus = std::make_shared<GuiMockS05Bus>();
        R9D09OctvbVfPanel panel(makeMockContext(bus));
        QCOMPARE(panel.objectName(), QStringLiteral("r9D09OctvbVfPanel"));
        QVERIFY(!panel.isLiveTraceActive());
        QCOMPARE(bus->totalOps.load(), 0u);
        QVERIFY(bus->ocmbWrites.empty());
    }

    void octvbReadWriteAndBoostGating() {
        auto bus = std::make_shared<GuiMockS05Bus>();
        bus->msrs[std::make_pair(0u, 0x1ADu)] = 0x3333343435353737ULL;
        bus->legacyOctvb[1u] = (1u << 24) | (90u << 16) | (70u << 8) | 1u;
        bus->legacyOctvb[2u] = (2u << 24) | (88u << 16) | (68u << 8) | 1u;
        bus->nvlTrlOctvb[(1u << 16) | (0u << 8) | 0u] = (1u << 8) | 72u;
        bus->nvlTrlOctvb[(1u << 16) | (1u << 8) | 0u] = (1u << 8) | 88u;

        R9D09OctvbVfPanel panel(makeMockContext(bus));

        // 1. octvb-read on ADL
        auto *readBtn = panel.findChild<QPushButton *>(QStringLiteral("r9D09OctvbReadBtn"));
        QVERIFY(readBtn != nullptr);
        readBtn->click();
        QCOMPARE(panel.octvbTable()->rowCount(), 2);
        QCOMPARE(panel.octvbTable()->item(0, 2)->text(), QStringLiteral("70"));
        QCOMPARE(panel.octvbTable()->item(1, 5)->text(), QStringLiteral("2"));

        // 2. octvb-write cancel hook issues ZERO writes
        int confirmCalls = 0;
        panel.setConfirmHook([&](const QString &, const QString &) {
            ++confirmCalls;
            return false;
        });
        const std::size_t writesBeforeCancel = bus->ocmbWrites.size();
        panel.octvbTable()->item(0, 2)->setText(QStringLiteral("75"));
        auto *writeBtn = panel.findChild<QPushButton *>(QStringLiteral("r9D09OctvbWriteBtn"));
        QVERIFY(writeBtn != nullptr);
        writeBtn->click();
        QCOMPARE(confirmCalls, 1);
        QCOMPARE(bus->ocmbWrites.size(), writesBeforeCancel);
        QVERIFY(panel.statusText().contains(QStringLiteral("cancelled"), Qt::CaseInsensitive));

        // 3. Invalid table text rejected BEFORE confirmation or hardware write
        panel.octvbTable()->item(0, 2)->setText(QStringLiteral("abc"));
        writeBtn->click();
        QCOMPARE(confirmCalls, 1);
        QCOMPARE(bus->ocmbWrites.size(), writesBeforeCancel);
        QVERIFY(panel.hasError());

        // 4. Confirmed octvb-write succeeds
        panel.octvbTable()->item(0, 2)->setText(QStringLiteral("76"));
        panel.setConfirmHook([&](const QString &, const QString &) {
            ++confirmCalls;
            return true;
        });
        writeBtn->click();
        QCOMPARE(confirmCalls, 2);
        QVERIFY(!panel.hasError());
        QCOMPARE((bus->legacyOctvb[1u] >> 8) & 0xffu, 76u);

        // 5. Read BCLK via OCMB + octvb-boost preview (read-only) vs confirmed apply on NVL CU1
        panel.findChild<QPushButton *>(QStringLiteral("r9D09ReadBclkBtn"))->click();
        QVERIFY(std::abs(panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D09BoostBclkSpin"))->value() - 100.25) < 1e-3);

        // Confirmed boost apply on ADL writes BOTH MSR 0x1AD boosted ratios, per-core ratios, AND OCTVB!
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09GenCombo")),
                        static_cast<int>(S05IntelGen::AdlRplRkl));
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09BoostKindCombo")),
                        static_cast<int>(OctvbBoostRequest::Kind::Plus1));
        panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D09BoostBclkSpin"))->setValue(100.0);
        panel.findChild<QLineEdit *>(QStringLiteral("r9D09BoostTrlEdit"))->setText(QStringLiteral("55,55,53,53,52,52,51,51"));
        panel.findChild<QLineEdit *>(QStringLiteral("r9D09BoostPerCoreEdit"))->setText(QStringLiteral("55,55,53,53,52,52,51,51"));
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QPushButton *>(QStringLiteral("r9D09BoostApplyBtn"))->click();
        QVERIFY(!panel.hasError());
        QCOMPARE(static_cast<unsigned>(bus->msrs[std::make_pair(0u, 0x1ADu)] & 0xffu), 56u);
        // D09-R10-05: Per-core ratio limits written for boosted cores (0..7)
        QCOMPARE(bus->perCoreRatioLimits[std::make_pair(0u, 0u)] & 0xffu, 56u);
        QCOMPARE(bus->perCoreRatioLimits[std::make_pair(2u, 0u)] & 0xffu, 54u);

        // Switch to NVL CU1: octvb-read MUST skip 0x80000124 octvb_support() probe (R8 Deltas #1/#2)
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09GenCombo")),
                        static_cast<int>(S05IntelGen::NovaLake));
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09CuCombo")), 1);
        const std::size_t ocmbBeforeNvlRead = bus->ocmbWrites.size();
        readBtn->click();
        QVERIFY(!panel.hasError());
        for (std::size_t idx = ocmbBeforeNvlRead; idx < bus->ocmbWrites.size(); ++idx) {
            QVERIFY(bus->ocmbWrites[idx].cmdHi != 0x80000124u);
        }

        // Seed non-sequential NVL CU1 active-core-count buckets {1,2,4,6,8,10,12,16} (D09-R10-05)
        static const std::uint32_t kNonSeqCounts[8] = {1u, 2u, 4u, 6u, 8u, 10u, 12u, 16u};
        for (std::uint32_t s = 0u; s < 8u; ++s) {
            bus->nvlTurboLimits[(0u << 16) | (1u << 8) | s] = (kNonSeqCounts[s] << 8) | (56u - (s / 2u));
        }

        // NVL CU1 +2 boost: preview (0 writes), cancel (0 writes), confirmed apply (GET 0x2a + SET 0x2b preserving coreCounts + per-core 0x1c/0x1d + OCTVB 0x25)
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09BoostKindCombo")),
                        static_cast<int>(OctvbBoostRequest::Kind::Plus2));
        panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D09BoostBclkSpin"))->setValue(100.0);
        panel.findChild<QLineEdit *>(QStringLiteral("r9D09BoostTrlEdit"))->setText(QStringLiteral("56,56,54,54"));
        panel.findChild<QLineEdit *>(QStringLiteral("r9D09BoostPerCoreEdit"))->setText(QStringLiteral("56,56,54,54"));
        panel.findChild<QLineEdit *>(QStringLiteral("r9D09CoreIdsEdit"))->setText(QStringLiteral("0x04, 0x05, 0x06, 0x07"));

        const std::size_t writesBeforePreview = bus->ocmbWrites.size();
        panel.findChild<QPushButton *>(QStringLiteral("r9D09BoostPreviewBtn"))->click();
        QCOMPARE(bus->ocmbWrites.size(), writesBeforePreview);
        QCOMPARE(panel.lastBoostPlan().error, 0);
        QCOMPARE(panel.lastBoostPlan().newTrlRatios[0], 58);

        // Cancel boost apply -> ZERO writes
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QPushButton *>(QStringLiteral("r9D09BoostApplyBtn"))->click();
        QCOMPARE(bus->ocmbWrites.size(), writesBeforePreview);

        // Confirmed boost apply -> GET 8x 0x2a, SET 8x 0x2b preserving non-sequential coreCounts, per-core 0x1c/0x1d, OCTVB 0x25
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QPushButton *>(QStringLiteral("r9D09BoostApplyBtn"))->click();
        QVERIFY(!panel.hasError());
        QCOMPARE(bus->ocmbWrites[writesBeforePreview].cmdHi, 0x8020002au);
        QCOMPARE(bus->ocmbWrites[writesBeforePreview + 8u].cmdHi, 0x8020002bu);
        QCOMPARE(bus->ocmbWrites[writesBeforePreview + 15u].cmdHi, 0x9020072bu);
        QCOMPARE(bus->nvlTurboLimits[(0u << 16) | (1u << 8) | 0u] & 0xffu, 58u);
        // Verify non-sequential active-core-count buckets preserved verbatim!
        for (std::uint32_t s = 0u; s < 8u; ++s) {
            QCOMPARE((bus->nvlTurboLimits[(0u << 16) | (1u << 8) | s] >> 8) & 0xffu, kNonSeqCounts[s]);
        }
        // Verify per-core ratio limits written for NVL CIDs 0x04..0x07
        QCOMPARE(bus->perCoreRatioLimits[std::make_pair(0u, 0x04u)] & 0xffu, 58u);
        QCOMPARE(bus->perCoreRatioLimits[std::make_pair(0u, 0x07u)] & 0xffu, 56u);
        // Verify OCTVB CU1 writes emitted
        bool sawNvlOctvbA = false;
        bool sawNvlOctvbB = false;
        for (std::size_t idx = writesBeforePreview; idx < bus->ocmbWrites.size(); ++idx) {
            if (bus->ocmbWrites[idx].cmdHi == 0x84200025u) sawNvlOctvbA = true;
            if (bus->ocmbWrites[idx].cmdHi == 0x94200025u) sawNvlOctvbB = true;
        }
        QVERIFY(sawNvlOctvbA && sawNvlOctvbB);

        // Until MHz edge cases: 0 -> "No Target!", below current -> "No Need!"
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09BoostKindCombo")),
                        static_cast<int>(OctvbBoostRequest::Kind::UntilMhz));
        panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D09BoostTargetMhzSpin"))->setValue(0.0);
        QVERIFY(!panel.previewOctvbBoost());
        QVERIFY(panel.statusText().contains(QStringLiteral("No Target!")));
        panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D09BoostTargetMhzSpin"))->setValue(5000.0);
        QVERIFY(!panel.previewOctvbBoost());
        QVERIFY(panel.statusText().contains(QStringLiteral("No Need!")));
    }

    void vfPointsReadWriteDieSenseAndTelemetry() {
        auto bus = std::make_shared<GuiMockS05Bus>();
        for (int pt = 0; pt < 16; ++pt) {
            bus->nvlVfPoints[(0x04u << 16) | (2u << 8) | static_cast<std::uint32_t>(pt)] =
                static_cast<std::uint32_t>(40 + pt);
        }
        bus->msrs[std::make_pair(0u, 0x196u)] = (500u << 16) | 300u; // 5001 MHz, 1250 mV
        bus->pcodeData[0x80000118u] = (2048u << 16) | 1024u;         // AC~0.9766, DC~1.9531

        R9D09OctvbVfPanel panel(makeMockContext(bus));
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09GenCombo")),
                        static_cast<int>(S05IntelGen::NovaLake));
        panel.findChild<QLineEdit *>(QStringLiteral("r9D09CoreIdsEdit"))->setText(QStringLiteral("0x04, 0x08"));
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09VfDomainCombo")), 2);

        // 1. vf-read
        panel.findChild<QPushButton *>(QStringLiteral("r9D09VfReadBtn"))->click();
        QVERIFY(!panel.hasError());
        QCOMPARE(panel.vfTable()->rowCount(), 16);
        QCOMPARE(panel.vfTable()->item(15, 1)->text(), QStringLiteral("15"));

        // 2. vf-write cancel -> ZERO writes
        panel.findChild<QSpinBox *>(QStringLiteral("r9D09VfRowSpin"))->setValue(15);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D09VfOffsetSpin"))->setValue(-50);
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        const std::size_t writesBefore = bus->ocmbWrites.size();
        panel.findChild<QPushButton *>(QStringLiteral("r9D09VfWriteBtn"))->click();
        QCOMPARE(bus->ocmbWrites.size(), writesBefore);

        // 3. Confirmed vf-write on NVL Ring row 15 writes 0-based pt=15, domain=2, leaving pt=0 untouched
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QPushButton *>(QStringLiteral("r9D09VfWriteBtn"))->click();
        QVERIFY(!panel.hasError());
        QCOMPARE((bus->nvlVfPoints[(0x04u << 16) | (2u << 8) | 0u] >> 21), 0u);
        QCOMPARE(panel.vfPoints()[15].offsetMv, -50);

        // 4. R8 Delta #3 MSR 0x196 telemetry
        panel.findChild<QPushButton *>(QStringLiteral("r9D09VfTelemetryBtn"))->click();
        const QString tele = panel.findChild<QLabel *>(QStringLiteral("r9D09VfTelemetryLabel"))->text();
        QVERIFY(tele.contains(QStringLiteral("1250 mV")));
        QVERIFY(tele.contains(QStringLiteral("MSR 0x196")));

        // 5. diesense-propose with live PCode AC/DC LL read + LLC 1 vs LLC 7 contrast
        panel.findChild<QPushButton *>(QStringLiteral("r9D09ReadAcDcLlBtn"))->click();
        QVERIFY(std::abs(panel.findChild<QDoubleSpinBox *>(QStringLiteral("r9D09DieSenseAcLlSpin"))->value() - 0.9766) < 0.01);

        auto *llcSpin = panel.findChild<QSpinBox *>(QStringLiteral("r9D09DieSenseLlcSpin"));
        panel.findChild<QSpinBox *>(QStringLiteral("r9D09DieSenseRowSpin"))->setValue(15);
        panel.findChild<QSpinBox *>(QStringLiteral("r9D09DieSenseTargetMvSpin"))->setValue(1300);

        llcSpin->setValue(1);
        QVERIFY(panel.findChild<QLabel *>(QStringLiteral("r9D09DieSenseVrmLlLabel"))->text().contains(QStringLiteral("1.70")));
        panel.findChild<QPushButton *>(QStringLiteral("r9D09DieSenseComputeBtn"))->click();
        QCOMPARE(panel.dieSenseTable()->rowCount(), 16);
        const int offsetLlc1 = panel.dieSenseProposal()[15].proposedOffsetMv;

        llcSpin->setValue(7);
        QVERIFY(panel.findChild<QLabel *>(QStringLiteral("r9D09DieSenseVrmLlLabel"))->text().contains(QStringLiteral("0.24")));
        panel.findChild<QPushButton *>(QStringLiteral("r9D09DieSenseComputeBtn"))->click();
        const int offsetLlc7 = panel.dieSenseProposal()[15].proposedOffsetMv;
        QVERIFY(offsetLlc1 > offsetLlc7);
        // D09-BUG-1 regression: verify proposal row 15 (ratio 55 -> 5500 MHz) matches exact
        // ELF target_diesense::get_load_current (0x9db1c0) + get_cooler (0x9db280) helpers.
        const double expectedLoad55 =
            s05ComputeDieSenseLoadCurrentA({5500.0, 4300.0, 8.0, 16.0, 1.0, 125.0});
        QVERIFY(std::abs(panel.dieSenseProposal()[15].loadCurrentA - expectedLoad55) < 1e-6);
        QVERIFY(std::abs(s05ComputeDieSenseLoadCurrentA({1500.0, 4300.0, 8.0, 16.0, 1.0, 125.0}) - 25.0) < 1e-6);
        const double expectedCooler =
            194.5313446 + 12.0 * (-4.200904846) + 1.0 * (-1.1) +
            80.0 * (-1.155860543) + 280.0 * 0.407579154 + 5.0;
        QVERIFY(std::abs(s05ComputeDieSenseCoolerScore({12.0, 1.0, 80.0, 0.0, 280.0}, 280.0) - expectedCooler) < 1e-6);
        QVERIFY(panel.findChild<QPlainTextEdit *>(QStringLiteral("r9D09DieSenseText"))
                    ->toPlainText()
                    .contains(QStringLiteral("VF Point 15")));
    }

    void vfCurveSweepTracePlotAndOcGate() {
        auto bus = std::make_shared<GuiMockS05Bus>();
        bus->pciHost[0xe8u] = (1u << 29); // OC enabled
        bus->msrs[std::make_pair(0u, 0x194u)] = (1u << 20); // OC locked initially
        bus->msrs[std::make_pair(0u, 0x195u)] = (1u << 3) | (1u << 4);
        bus->msrs[std::make_pair(0u, 0x1ADu)] = 0x3232333334343535ULL;
        bus->msrs[std::make_pair(0u, 0x650u)] = 0x2828282828282828ULL;
        bus->msrs[std::make_pair(0u, 0x196u)] = (480u << 16) | 300u; // 5001 MHz, 1200 mV
        bus->perfStatusByRatio[48] = (static_cast<std::uint64_t>(9200u) << 32) | (48u << 8);
        bus->perfStatusByRatio[50] = (static_cast<std::uint64_t>(9830u) << 32) | (50u << 8);
        bus->perfStatusByRatio[52] = (static_cast<std::uint64_t>(10400u) << 32) | (52u << 8);
        bus->ring621ByRatio[48] = (static_cast<std::uint64_t>(8600u) << 16) | 48u;
        bus->ring621ByRatio[50] = (static_cast<std::uint64_t>(9011u) << 16) | 50u;
        bus->ring621ByRatio[52] = (static_cast<std::uint64_t>(9400u) << 16) | 52u;

        R9D09OctvbVfPanel panel(makeMockContext(bus));
        panel.show();

        // 1. oc-gate locked vs unlocked
        panel.findChild<QPushButton *>(QStringLiteral("r9D09OcGateReadBtn"))->click();
        QVERIFY(!panel.lastOcGate().ok);
        QVERIFY(panel.lastOcGate().ocLock);
        QVERIFY(panel.findChild<QLabel *>(QStringLiteral("r9D09OcGateStatusLabel"))
                    ->text()
                    .contains(QStringLiteral("BLOCKED")));

        // NVL OC-locked sweep MUST fail with -EACCES and 0 OCMB writes in SafeHardwareWrite!
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09GenCombo")),
                        static_cast<int>(S05IntelGen::NovaLake));
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        const std::size_t ocmbBeforeLockedNvl = bus->ocmbWrites.size();
        QVERIFY(!panel.runVfCurveSweep());
        QCOMPARE(panel.lastSweepResult().error, -EACCES);
        QCOMPARE(bus->ocmbWrites.size(), ocmbBeforeLockedNvl);

        // Switch back to ADL and unlock OC -> oc-gate OK
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09GenCombo")),
                        static_cast<int>(S05IntelGen::AdlRplRkl));
        bus->msrs[std::make_pair(0u, 0x194u)] = 0u;
        panel.findChild<QPushButton *>(QStringLiteral("r9D09OcGateReadBtn"))->click();
        QVERIFY(panel.lastOcGate().ok);
        QCOMPARE(panel.findChild<QLabel *>(QStringLiteral("r9D09OcGateStatusLabel"))->text(),
                 QStringLiteral("Gate: OK"));

        // 2. vf-curve confirmation cancel -> ZERO OCMB writes
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        const unsigned opsBeforeSweepCancel = bus->totalOps.load();
        panel.findChild<QPushButton *>(QStringLiteral("r9D09CurveRunBtn"))->click();
        QCOMPARE(bus->totalOps.load(), opsBeforeSweepCancel);

        // 3. Confirmed vf-curve sweep (ADL Big + Ring + Atom) populates table & R9SimpleCurveWidget
        panel.setConfirmHook([](const QString &, const QString &) { return true; });
        panel.findChild<QCheckBox *>(QStringLiteral("r9D09CurveRingCheck"))->setChecked(true);
        panel.findChild<QCheckBox *>(QStringLiteral("r9D09CurveAtomCheck"))->setChecked(true);
        panel.findChild<QPushButton *>(QStringLiteral("r9D09CurveRunBtn"))->click();
        QVERIFY(!panel.hasError());
        QVERIFY(panel.lastSweepResult().turboLimitsRestored);
        QCOMPARE(panel.curveTable()->rowCount(), 9);
        QCOMPARE(panel.vfCurvePlot()->seriesCount(), 3);

        // Render R9SimpleCurveWidget directly into a QPixmap (offscreen & Xvfb safe)
        panel.subTabs()->setCurrentIndex(3);
        QCoreApplication::processEvents();
        const QPixmap plotShot = panel.vfCurvePlot()->grab();
        QVERIFY(!plotShot.isNull() && plotShot.width() >= 300 && plotShot.height() >= 180);
        QVERIFY(panel.vfCurvePlot()->paintCount() >= 1u);

        // 4. vf-trace single poll on ADL (MSR 0x198) -> switch to NVL (MSR 0x196) resets stale traceSession_!
        bus->msrs[std::make_pair(0u, 0x198u)] = (static_cast<std::uint64_t>(8192u) << 32) | (45u << 8); // 4500 MHz, 1000 mV
        bus->perfStatusByRatio.clear();
        panel.findChild<QPushButton *>(QStringLiteral("r9D09TracePollOnceBtn"))->click();
        QCOMPARE(panel.traceTable()->rowCount(), 1);
        QCOMPARE(panel.traceSamples()[0].voltMv, 1000);

        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09GenCombo")),
                        static_cast<int>(S05IntelGen::NovaLake));
        panel.findChild<QPushButton *>(QStringLiteral("r9D09TracePollOnceBtn"))->click();
        QCOMPARE(panel.traceTable()->rowCount(), 2);
        QCOMPARE(panel.traceSamples()[1].voltMv, 1200);
        QCOMPARE(panel.vfCurvePlot()->seriesCount(), 4);

        panel.findChild<QSpinBox *>(QStringLiteral("r9D09TraceIntervalSpin"))->setValue(50);
        panel.startLiveTrace();
        QVERIFY(panel.isLiveTraceActive());
        QTRY_VERIFY_WITH_TIMEOUT(panel.traceSamples().size() >= 4u, 1500);
        panel.stopLiveTrace();
        QVERIFY(!panel.isLiveTraceActive());

        // Export curve CSV to temp dir
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString csvPath = tmpDir.filePath(QStringLiteral("vf_curve.csv"));
        QVERIFY(panel.exportCurveCsvToFile(csvPath));
        QFile f(csvPath);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QString csvText = QString::fromUtf8(f.readAll());
        QVERIFY(csvText.startsWith(QStringLiteral("Domain,Freq,Volt\n")));
        QVERIFY(csvText.contains(QStringLiteral("Big,")));
        QVERIFY(csvText.contains(QStringLiteral("Ring,")));
        QVERIFY(csvText.contains(QStringLiteral("Atom,")));
    }

    void offlineCaptureLoadAndSnapshotRoundTrip() {
        // Detached panel (ZERO live hardware bus!)
        R9PanelLiveContext offlineCtx;
        offlineCtx.suppressDialogs = true;
        R9D09OctvbVfPanel panel(offlineCtx);

        // Live actions must fail cleanly when detached
        QVERIFY(!panel.readOctvb());
        QVERIFY(panel.hasError());

        // 1. Load S05 VF Curve Sweep offline capture
        const QString curveCap = QStringLiteral(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"s05-vf-curve-sweep\",\"pci_vendor\":32902,"
            "\"inputs\":{\"gen\":\"nvl\",\"per_core\":false,"
            "\"oc_gate\":{\"oc_lock\":false,\"oc_enable\":true,\"oc_optin\":true},"
            "\"sweep_samples\":[{\"freq_mhz\":5200,\"volt_mv\":1250},{\"freq_mhz\":4800,\"volt_mv\":1300}]}}");
        QVERIFY(panel.loadCaptureJson(curveCap));
        QCOMPARE(panel.lastSweepResult().bigSamples.size(), static_cast<std::size_t>(2u));
        QCOMPARE(panel.lastSweepResult().bigSamples[0].freqMhz, 4800);
        QCOMPARE(panel.lastSweepResult().bigSamples[0].voltMv, 1300);
        QCOMPARE(panel.vfCurvePlot()->seriesCount(), 1);

        // 2. Load S05 Target DieSense offline capture
        const QString dsCap = QStringLiteral(
            "{\"schema\":1,\"board\":\"z790\",\"action\":\"s05-target-diesense-propose\",\"pci_vendor\":32902,"
            "\"inputs\":{\"vf_points\":[{\"point_index\":1,\"ratio\":45,\"offset_mv\":0},"
            "{\"point_index\":2,\"ratio\":55,\"offset_mv\":0}],"
            "\"llc_level\":4,\"ac_ll_mohm\":0.5,\"dc_ll_mohm\":0.98,"
            "\"selected_row\":1,\"target_diesense_mv\":1280}}");
        QVERIFY(panel.loadCaptureJson(dsCap));
        QCOMPARE(panel.vfTable()->rowCount(), 2);
        QCOMPARE(panel.dieSenseTable()->rowCount(), 2);
        QVERIFY(panel.findChild<QPlainTextEdit *>(QStringLiteral("r9D09DieSenseText"))
                    ->toPlainText()
                    .contains(QStringLiteral("VF Point 2")));

        // 3. Load S05 OCTVB5 + VF Trace offline captures
        const QString octCap = QStringLiteral(
            "{\"schema\":1,\"board\":\"nvl\",\"action\":\"s05-octvb5-apply\",\"pci_vendor\":32902,"
            "\"inputs\":{\"compute_unit\":1,\"selector_idx\":0,\"bclk_mhz\":100.0,"
            "\"boost_action\":\"+2\",\"trl_ratios_cu\":[56,56],\"percore_ratios\":[56,56]}}");
        QVERIFY(panel.loadCaptureJson(octCap));
        QCOMPARE(panel.octvbTable()->rowCount(), 2);

        const QString traceCap = QStringLiteral(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"s05-vf-trace-poll\",\"pci_vendor\":32902,"
            "\"inputs\":{\"gen\":\"nvl\",\"bclk_mhz\":100.0,\"can_start\":true,"
            "\"samples\":[{\"msr196\":\"0x01e0012c\"}]}}");
        QVERIFY(panel.loadCaptureJson(traceCap));
        QCOMPARE(panel.traceSamples().size(), static_cast<std::size_t>(1u));
        QCOMPARE(panel.traceSamples()[0].voltMv, 1200);

        // 4. Non-Intel (AMD 0x1022) capture MUST be rejected!
        const QString amdBad = QStringLiteral(
            "{\"schema\":1,\"board\":\"global\",\"action\":\"s05-vf-trace-poll\",\"pci_vendor\":4130,"
            "\"inputs\":{\"gen\":\"nvl\",\"bclk_mhz\":100.0,\"can_start\":true,"
            "\"samples\":[{\"msr196\":\"0x01e0012c\"}]}}");
        QVERIFY(!panel.loadCaptureJson(amdBad));
        QVERIFY(panel.hasError());

        // 5. Export full workbench snapshot JSON + active table CSV and round-trip into fresh panel
        QTemporaryDir tmpDir;
        QVERIFY(tmpDir.isValid());
        const QString snapPath = tmpDir.filePath(QStringLiteral("d09_snapshot.json"));
        const QString csvPath = tmpDir.filePath(QStringLiteral("d09_active.csv"));
        QVERIFY(panel.exportSnapshotToFile(snapPath));
        QVERIFY(panel.exportActiveTableCsvToFile(csvPath));

        R9D09OctvbVfPanel reloaded(offlineCtx);
        QVERIFY(reloaded.loadCaptureFile(snapPath));
        QCOMPARE(reloaded.octvbEntries().size(), panel.octvbEntries().size());
        QCOMPARE(reloaded.vfPoints().size(), panel.vfPoints().size());
        QCOMPARE(reloaded.dieSenseProposal().size(), panel.dieSenseProposal().size());
        QCOMPARE(reloaded.lastSweepResult().bigSamples.size(),
                 panel.lastSweepResult().bigSamples.size());
        QCOMPARE(reloaded.traceSamples().size(), panel.traceSamples().size());
        QVERIFY(reloaded.vfCurvePlot()->seriesCount() >= 2);
    }

    void suppressDialogsEnvHonoredInSetLiveContext() {
        // W-04: OCTOOL_SUPPRESS_DIALOGS re-checked in setLiveContext() and setSuppressDialogs(false)
        const bool hadEnv = qEnvironmentVariableIsSet("OCTOOL_SUPPRESS_DIALOGS");
        const QByteArray prevEnv = hadEnv ? qgetenv("OCTOOL_SUPPRESS_DIALOGS") : QByteArray();
        qunsetenv("OCTOOL_SUPPRESS_DIALOGS");

        R9PanelLiveContext unsuppressedCtx;
        unsuppressedCtx.suppressDialogs = false;
        R9D09OctvbVfPanel panel(unsuppressedCtx);

        qputenv("OCTOOL_SUPPRESS_DIALOGS", "1");
        panel.setLiveContext(unsuppressedCtx);
        panel.setSuppressDialogs(false);
        QVERIFY(!panel.loadCaptureFile(QString()));
        QVERIFY(panel.statusText().contains(QStringLiteral("suppressed"), Qt::CaseInsensitive));

        if (hadEnv) {
            qputenv("OCTOOL_SUPPRESS_DIALOGS", prevEnv);
        } else {
            qunsetenv("OCTOOL_SUPPRESS_DIALOGS");
        }
    }

    void authenticAmdHostEnodevGuards() {
        auto amdBus = std::make_shared<GuiMockS05Bus>();
        amdBus->simulateAuthenticAmd = true;
        amdBus->pciHost[0xe8u] = 0u;

        // 1. ZERO ops in constructor (not even CPUID!)
        R9D09OctvbVfPanel panel(makeMockContext(amdBus));
        QCOMPARE(amdBus->totalOps.load(), 0u);
        QCOMPARE(amdBus->hwBusOps.load(), 0u);
        QCOMPARE(amdBus->cpuidOps.load(), 0u);
        QVERIFY(!panel.isLiveTraceActive());

        // 2. Cancelled write dialogs issue ZERO ops (including zero CPUID)
        panel.setConfirmHook([](const QString &, const QString &) { return false; });
        panel.findChild<QPushButton *>(QStringLiteral("r9D09OctvbAddRowBtn"))->click();
        QVERIFY(!panel.writeOctvb());
        QVERIFY(!panel.applyOctvbBoost());
        QVERIFY(!panel.writeVfPoint());
        QVERIFY(!panel.runVfCurveSweep());
        QCOMPARE(amdBus->totalOps.load(), 0u);
        QCOMPARE(amdBus->hwBusOps.load(), 0u);

        auto verifyEnodevStatus = [&]() {
            QVERIFY(panel.hasError());
            QCOMPARE(panel.lastErrorCode(), -ENODEV);
            QVERIFY(panel.statusText().contains(QStringLiteral("ENODEV")));
            QVERIFY(panel.statusText().contains(QStringLiteral("AuthenticAMD")));
            QCOMPARE(amdBus->hwBusOps.load(), 0u);
            QVERIFY(amdBus->ocmbWrites.empty());
        };

        // 3. oc-gate on NVL (default bug target) and ARL refuses cleanly with -ENODEV + 0 PCI/MSR ops
        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09GenCombo")),
                        static_cast<int>(S05IntelGen::NovaLake));
        QVERIFY(!panel.readOcGate());
        QVERIFY(!panel.lastOcGate().ok);
        verifyEnodevStatus();

        selectComboData(panel.findChild<QComboBox *>(QStringLiteral("r9D09GenCombo")),
                        static_cast<int>(S05IntelGen::ArrowLake));
        QVERIFY(!panel.readOcGate());
        verifyEnodevStatus();

        // 4. All remaining live read & confirmed write slots refuse with -ENODEV + 0 HW ops
        panel.setConfirmHook([](const QString &, const QString &) { return true; });

        QVERIFY(!panel.readOctvb());
        verifyEnodevStatus();

        QVERIFY(!panel.writeOctvb());
        verifyEnodevStatus();

        QVERIFY(!panel.readBclkFromOcmb());
        verifyEnodevStatus();

        QVERIFY(!panel.applyOctvbBoost());
        verifyEnodevStatus();

        QVERIFY(!panel.readVfPoints());
        verifyEnodevStatus();

        QVERIFY(!panel.writeVfPoint());
        verifyEnodevStatus();

        QVERIFY(!panel.readVfTelemetry());
        verifyEnodevStatus();

        QVERIFY(!panel.readAcDcLoadline());
        verifyEnodevStatus();

        // 5. computeDieSenseProposal() (12th live slot) refuses on AMD live bus BOTH before & after offline VF load
        QVERIFY(!panel.computeDieSenseProposal());
        verifyEnodevStatus();

        const QString dsCap = QStringLiteral(
            "{\"schema\":1,\"board\":\"z790\",\"action\":\"s05-target-diesense-propose\",\"pci_vendor\":32902,"
            "\"inputs\":{\"vf_points\":[{\"point_index\":1,\"ratio\":45,\"offset_mv\":0},"
            "{\"point_index\":2,\"ratio\":55,\"offset_mv\":0}],"
            "\"llc_level\":4,\"ac_ll_mohm\":0.5,\"dc_ll_mohm\":0.98,"
            "\"selected_row\":1,\"target_diesense_mv\":1280}}");
        QVERIFY(panel.loadCaptureJson(dsCap));
        QVERIFY(!panel.computeDieSenseProposal());
        verifyEnodevStatus();

        // 6. vf-curve & vf-trace (incl. startLiveTrace timer stop!) refuse with -ENODEV + 0 HW ops
        QVERIFY(!panel.runVfCurveSweep());
        QCOMPARE(panel.lastSweepResult().error, -ENODEV);
        verifyEnodevStatus();

        QVERIFY(!panel.pollVfTraceOnce());
        QVERIFY(!panel.isLiveTraceActive());
        verifyEnodevStatus();

        panel.startLiveTrace();
        QVERIFY(!panel.isLiveTraceActive());
        verifyEnodevStatus();

        QVERIFY(amdBus->cpuidOps.load() > 0u);
        QCOMPARE(amdBus->hwBusOps.load(), 0u);
    }

    void sprWsAutoDetectOcGateAndVfReadDiag() {
        auto sprBus = std::make_shared<GuiMockS05Bus>();
        sprBus->cpuidLeaf1Eax = 0x000806F8u; // SPR-WS 06_8F stepping 8
        sprBus->pciHost[0xe8u] = 0u;
        sprBus->msrs[std::make_pair(0u, 0x194u)] = 0x0e0000ULL;
        sprBus->msrs[std::make_pair(0u, 0x195u)] = 0ULL;
        sprBus->ocmbCaps01 = 0x000007a0u;
        sprBus->octvbSupported = false;
        sprBus->legacyVfMissStatus = 0x05u; // OC_NOT_SUPPORTED on per-point VF curve
        sprBus->legacyVfPoints[(0u << 16) | (0u << 8) | 0u] = 0x00149730u; // 48x @ 1148 mV

        // 1. ZERO ctor I/O + SprHedt appended at index 4 without shifting 0..3
        R9D09OctvbVfPanel panel(makeMockContext(sprBus));
        QCOMPARE(sprBus->totalOps.load(), 0u);
        auto *genCombo = panel.findChild<QComboBox *>(QStringLiteral("r9D09GenCombo"));
        QVERIFY(genCombo != nullptr);
        QCOMPARE(genCombo->count(), 5);
        QCOMPARE(genCombo->currentIndex(), 1);
        QCOMPARE(genCombo->itemData(0).toInt(), static_cast<int>(S05IntelGen::LegacyCml));
        QCOMPARE(genCombo->itemData(1).toInt(), static_cast<int>(S05IntelGen::AdlRplRkl));
        QCOMPARE(genCombo->itemData(2).toInt(), static_cast<int>(S05IntelGen::ArrowLake));
        QCOMPARE(genCombo->itemData(3).toInt(), static_cast<int>(S05IntelGen::NovaLake));
        QCOMPARE(genCombo->itemData(4).toInt(), static_cast<int>(S05IntelGen::SprHedt));

        // 2. readOcGate() on SPR-WS uses OCMB 0x01 with 0 PCI ops & displays OCMB caps + OC_BINS
        QVERIFY(panel.readOcGate());
        QVERIFY(!panel.hasError());
        QVERIFY(panel.lastOcGate().ok);
        QCOMPARE(QString::fromStdString(panel.lastOcGate().ocEnableSource), QStringLiteral("ocmb_0x01"));
        QCOMPARE(panel.lastOcGate().ocmbCapsRaw, 0x000007a0u);
        QCOMPARE(static_cast<int>(panel.lastOcGate().ocBins), 7);
        QVERIFY(!panel.lastOcGate().capid0bValid);
        QCOMPARE(sprBus->pciOps.load(), 0u);
        QVERIFY(panel.statusText().contains(QStringLiteral("OCMB 0x01")));
        QVERIFY(panel.statusText().contains(QStringLiteral("0x000007a0")));
        QVERIFY(panel.statusText().contains(QStringLiteral("OC_BINS=7")));

        // 3. readVfPoints() on SPR-WS surfaces 0x05 OC_NOT_SUPPORTED + domain_target (48x @ 1148 mV)
        QVERIFY(!panel.readVfPoints());
        QVERIFY(panel.hasError());
        QCOMPARE(panel.lastErrorCode(), -ENOTSUP);
        QCOMPARE(panel.vfTable()->rowCount(), 0);
        QVERIFY(panel.statusText().contains(QStringLiteral("0x05")));
        QVERIFY(panel.statusText().contains(QStringLiteral("OC_NOT_SUPPORTED")));
        QVERIFY(panel.statusText().contains(QStringLiteral("48x")));
        QVERIFY(panel.statusText().contains(QStringLiteral("1148 mV")));
        QVERIFY(!panel.statusText().contains(QStringLiteral("succeeded")));
    }
};

QTEST_MAIN(R9D09GuiTest)
#include "r9_d09_gui_test.moc"
